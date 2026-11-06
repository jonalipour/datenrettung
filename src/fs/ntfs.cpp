// NTFS: liest die MFT (Master File Table) direkt – auch gelöschte Einträge.
#include <algorithm>
#include <map>

#include "fs_internal.h"

namespace fsr {

namespace {

constexpr std::uint64_t kRefMask = 0x0000FFFFFFFFFFFFULL;

struct RecInfo {
    std::int32_t node = -1;
    std::uint16_t seq = 0;
    std::uint64_t parentRef = 0;
    bool used = false;
    bool dir = false;
};

class NtfsVolume {
public:
    NtfsVolume(Source& disk, i64 volOff, Catalog& cat, std::int32_t root, const ScanProgress& p)
        : disk_(disk), volOff_(volOff), cat_(cat), root_(root), tick_(p, cat) {}
    bool scan();

private:
    struct Attr {
        std::uint32_t type;
        const std::uint8_t* p;
        std::uint32_t len;
    };
    bool fixup(std::uint8_t* rec);
    std::vector<Attr> attrs(const std::uint8_t* rec);
    void decodeRuns(const std::uint8_t* a, std::uint32_t len, std::vector<Extent>& out);
    bool readRecord(std::uint64_t nr, std::vector<std::uint8_t>& buf);
    void parseRecord(std::uint64_t nr, std::uint8_t* rec, bool damaged);

    Source& disk_;
    i64 volOff_;
    Catalog& cat_;
    std::int32_t root_;
    ProgressTicker tick_;
    i64 bps_ = 512, cs_ = 4096, recSize_ = 1024;
    std::vector<Extent> mft_;
    i64 mftSize_ = 0;
    std::vector<RecInfo> recs_;
    struct ExtData {
        std::uint64_t base;
        std::vector<Extent> extents;
        i64 size = -1;              // nur im Stück ab VCN 0 bekannt
        std::uint32_t compUnit = 0;
        bool compressed = false, encrypted = false;
    };
    std::vector<ExtData> extData_;  // Datenstücke aus Erweiterungs-Datensätzen
    struct ExtName {
        std::uint64_t base;
        std::string name;
        std::uint64_t parentRef;
        int rank;
    };
    std::vector<ExtName> extNames_;  // Dateinamen, die in Erweiterungs-Datensätzen stehen
    std::vector<Extent> bitmapExtents_;
    i64 bitmapSize_ = 0;
    std::size_t damagedRecords_ = 0;
};

bool NtfsVolume::fixup(std::uint8_t* rec) {
    std::uint16_t usaOff = U16(rec + 4), usaCount = U16(rec + 6);
    if (usaOff + usaCount * 2u > recSize_ || usaCount == 0) return false;
    std::uint16_t usn = U16(rec + usaOff);
    bool ok = true;
    for (std::uint16_t i = 1; i < usaCount; ++i) {
        std::size_t end = static_cast<std::size_t>(i) * 512 - 2;
        if (end + 2 > static_cast<std::size_t>(recSize_)) break;
        if (U16(rec + end) != usn) ok = false;
        rec[end] = rec[usaOff + 2 * i];
        rec[end + 1] = rec[usaOff + 2 * i + 1];
    }
    return ok;
}

std::vector<NtfsVolume::Attr> NtfsVolume::attrs(const std::uint8_t* rec) {
    std::vector<Attr> out;
    std::uint32_t off = U16(rec + 20);
    while (off + 16 <= recSize_) {
        std::uint32_t type = U32(rec + off);
        if (type == 0xFFFFFFFF) break;
        std::uint32_t len = U32(rec + off + 4);
        if (len < 16 || off + len > recSize_ || (len & 7)) break;
        out.push_back(Attr{type, rec + off, len});
        off += len;
    }
    return out;
}

void NtfsVolume::decodeRuns(const std::uint8_t* a, std::uint32_t len, std::vector<Extent>& out) {
    std::uint64_t vcn = U64(a + 16);
    std::uint32_t pos = U16(a + 32);
    std::int64_t lcn = 0;
    while (pos < len) {
        std::uint8_t h = a[pos];
        if (h == 0) break;
        int lb = h & 0x0F, ob = h >> 4;
        if (lb == 0 || lb > 8 || ob > 8 || pos + 1 + lb + ob > len) break;
        std::uint64_t runLen = 0;
        for (int i = 0; i < lb; ++i) runLen |= static_cast<std::uint64_t>(a[pos + 1 + i]) << (8 * i);
        std::int64_t delta = 0;
        for (int i = 0; i < ob; ++i) delta |= static_cast<std::int64_t>(a[pos + 1 + lb + i]) << (8 * i);
        if (ob > 0 && (a[pos + lb + ob] & 0x80)) delta |= -(std::int64_t(1) << (8 * ob));  // Vorzeichen
        if (ob == 0) {
            AddExtent(out, static_cast<i64>(vcn) * cs_, -1, static_cast<i64>(runLen) * cs_);
        } else {
            lcn += delta;
            AddExtent(out, static_cast<i64>(vcn) * cs_, volOff_ + lcn * cs_, static_cast<i64>(runLen) * cs_);
        }
        vcn += runLen;
        pos += 1 + lb + ob;
    }
}

bool NtfsVolume::readRecord(std::uint64_t nr, std::vector<std::uint8_t>& buf) {
    i64 off = static_cast<i64>(nr) * recSize_;
    buf.assign(static_cast<std::size_t>(recSize_), 0);
    for (const Extent& e : mft_) {
        if (off >= e.fileOffset && off + recSize_ <= e.fileOffset + e.length && e.diskOffset >= 0)
            return disk_.read(e.diskOffset + (off - e.fileOffset), buf.data(), buf.size()) == 0;
    }
    return false;
}

void NtfsVolume::parseRecord(std::uint64_t nr, std::uint8_t* rec, bool damaged) {
    if (std::memcmp(rec, "FILE", 4) != 0) return;
    if (!fixup(rec)) damaged = true;
    std::uint16_t flags = U16(rec + 22);
    std::uint64_t baseRef = U64(rec + 32) & kRefMask;
    bool used = (flags & 1) != 0;
    bool dir = (flags & 2) != 0;
    std::uint16_t seq = U16(rec + 16);

    auto list = attrs(rec);
    if (baseRef != 0) {
        // Dateiname kann ebenfalls ausgelagert sein
        for (const Attr& a : list) {
            if (a.type != 0x30 || a.p[8]) continue;
            const std::uint8_t* v = a.p + U16(a.p + 20);
            std::uint32_t vlen = U32(a.p + 16);
            if (vlen < 66 || v + vlen > a.p + a.len) continue;
            int len = v[64], ns = v[65];
            if (66u + len * 2u > vlen) continue;
            std::vector<std::uint16_t> w(static_cast<std::size_t>(len));
            for (int i = 0; i < len; ++i) w[static_cast<std::size_t>(i)] = U16(v + 66 + 2 * i);
            extNames_.push_back(ExtName{baseRef, Utf16ToUtf8(w.data(), w.size()), U64(v),
                                        (ns == 1 || ns == 3) ? 3 : (ns == 0 ? 2 : 1)});
        }
        // Erweiterungs-Datensatz: weitere Datenstücke einer großen, zerstückelten Datei
        for (const Attr& a : list)
            if (a.type == 0x80 && a.p[8] && a.p[9] == 0) {
                ExtData ed;
                ed.base = baseRef;
                decodeRuns(a.p, a.len, ed.extents);
                if (U64(a.p + 16) == 0) {
                    // erstes Stück: enthält die echte Dateigröße (die Größe im $FILE_NAME ist oft 0)
                    ed.size = static_cast<i64>(U64(a.p + 48));
                    std::uint16_t af = U16(a.p + 12);
                    ed.compressed = (af & 0x0001) != 0;
                    ed.encrypted = (af & 0x4000) != 0;
                    if (ed.compressed) ed.compUnit = static_cast<std::uint32_t>(cs_ << U16(a.p + 34));
                }
                extData_.push_back(std::move(ed));
            }
        return;
    }

    Node n;
    std::uint64_t parentRef = 0;
    int bestNs = -1;
    bool haveData = false;
    bool hasAttrList = false;
    std::uint32_t fileAttrs = 0;
    for (const Attr& a : list) {
        bool nonRes = a.p[8] != 0;
        std::uint8_t nameLen = a.p[9];
        const std::uint8_t* v = nonRes ? nullptr : a.p + U16(a.p + 20);
        std::uint32_t vlen = nonRes ? 0 : U32(a.p + 16);
        if (!nonRes && (v + vlen > a.p + a.len)) continue;
        switch (a.type) {
        case 0x10:  // $STANDARD_INFORMATION
            if (vlen >= 48) {
                n.created = static_cast<std::int64_t>(U64(v));
                n.modified = static_cast<std::int64_t>(U64(v + 8));
                n.accessed = static_cast<std::int64_t>(U64(v + 24));
                fileAttrs = U32(v + 32);
            }
            break;
        case 0x30:  // $FILE_NAME
            if (vlen >= 66) {
                int len = v[64], ns = v[65];
                if (66u + len * 2u > vlen) break;
                int rank = (ns == 1 || ns == 3) ? 3 : (ns == 0 ? 2 : 1);
                if (rank > bestNs) {
                    bestNs = rank;
                    std::vector<std::uint16_t> w(static_cast<std::size_t>(len));
                    for (int i = 0; i < len; ++i) w[static_cast<std::size_t>(i)] = U16(v + 66 + 2 * i);
                    n.name = Utf16ToUtf8(w.data(), w.size());
                    parentRef = U64(v);
                    if (!haveData) n.size = static_cast<i64>(U64(v + 48));
                    if (n.created == 0) {
                        n.created = static_cast<std::int64_t>(U64(v + 8));
                        n.modified = static_cast<std::int64_t>(U64(v + 16));
                    }
                }
            }
            break;
        case 0x20:  // $ATTRIBUTE_LIST: Teile stehen in Erweiterungs-Datensätzen
            hasAttrList = true;
            break;
        case 0x60:  // $VOLUME_NAME
            if (nr == 3 && vlen > 0) {
                std::vector<std::uint16_t> w(vlen / 2);
                for (std::size_t i = 0; i < w.size(); ++i) w[i] = U16(v + 2 * i);
                std::string label = Utf16ToUtf8(w.data(), w.size());
                if (!label.empty()) cat_.nodes[static_cast<std::size_t>(root_)].name += " \xE2\x80\x9E" + label + "\xE2\x80\x9C";
            }
            break;
        case 0x80:  // $DATA (nur der unbenannte Hauptstrom)
            if (nameLen != 0) break;
            haveData = true;
            if (nonRes) {
                std::uint16_t af = U16(a.p + 12);
                if (U64(a.p + 16) == 0) {
                    n.size = static_cast<i64>(U64(a.p + 48));
                    i64 init = static_cast<i64>(U64(a.p + 56));
                    if (af & 0x0001) {
                        n.flags |= NodeCompressed;
                        n.compUnit = static_cast<std::uint32_t>(cs_ << U16(a.p + 34));
                    }
                    if (af & 0x4000) n.flags |= NodeEncrypted;
                    (void)init;
                }
                decodeRuns(a.p, a.len, n.extents);
            } else {
                n.size = vlen;
                n.resident.assign(reinterpret_cast<const char*>(v), vlen);
            }
            break;
        default: break;
        }
    }

    if (nr == 6) {  // $Bitmap: Belegung der Cluster
        bitmapExtents_ = n.extents;
        bitmapSize_ = n.size;
    }
    if (nr < 24 && nr != 5) return;  // Systemdateien
    if (n.name.empty() && !hasAttrList) return;  // Name kommt sonst aus einem Erweiterungs-Datensatz
    if (nr == 5) {
        recs_[nr].node = root_;
        recs_[nr].seq = seq;
        recs_[nr].used = true;
        recs_[nr].dir = true;
        return;
    }
    if (dir) {
        n.flags |= NodeDir;
        n.size = 0;
        n.extents.clear();
        n.resident.clear();
    }
    if (!used) n.flags |= NodeDeleted;
    if (damaged) n.flags |= NodeMetaDamaged;
    if (fileAttrs & 0x02) n.flags |= NodeHidden;
    if (fileAttrs & 0x04) n.flags |= NodeSystem;
    if (fileAttrs & 0x4000) n.flags |= NodeEncrypted;
    if (!dir && !haveData && n.size > 0) n.flags |= NodeTruncated;
    n.parent = -1;

    std::int32_t idx = static_cast<std::int32_t>(cat_.nodes.size());
    cat_.nodes.push_back(std::move(n));  // Eltern werden nach dem Durchlauf verknüpft
    recs_[nr].node = idx;
    recs_[nr].seq = seq;
    recs_[nr].parentRef = parentRef;
    recs_[nr].used = used;
    recs_[nr].dir = dir;
}

bool NtfsVolume::scan() {
    std::uint8_t bs[512];
    disk_.read(volOff_, bs, sizeof bs);
    bps_ = U16(bs + 11);
    int spc = bs[13];
    if (spc > 0x80) spc = 1 << (256 - spc);
    cs_ = bps_ * spc;
    std::int8_t cpr = static_cast<std::int8_t>(bs[64]);
    recSize_ = cpr > 0 ? cpr * cs_ : (i64(1) << (-cpr));
    if (cs_ <= 0 || recSize_ < 512 || recSize_ > 65536) {
        cat_.notes.push_back("NTFS: Bootsektor unplausibel.");
        return true;
    }
    i64 mftPos = volOff_ + static_cast<i64>(U64(bs + 48)) * cs_;
    i64 mirrPos = volOff_ + static_cast<i64>(U64(bs + 56)) * cs_;

    // Datensatz 0 ($MFT) beschreibt, wo die MFT selbst liegt – notfalls aus der Spiegelkopie
    std::vector<std::uint8_t> r0(static_cast<std::size_t>(recSize_));
    bool ok0 = disk_.read(mftPos, r0.data(), r0.size()) == 0 && std::memcmp(r0.data(), "FILE", 4) == 0;
    if (!ok0) {
        cat_.notes.push_back("NTFS: MFT-Anfang defekt, verwende Spiegelkopie ($MFTMirr).");
        disk_.read(mirrPos, r0.data(), r0.size());
    }
    if (std::memcmp(r0.data(), "FILE", 4) != 0) {
        cat_.notes.push_back("NTFS: MFT nicht lesbar.");
        return true;
    }
    fixup(r0.data());
    std::vector<std::uint64_t> extRecs;
    for (const Attr& a : attrs(r0.data())) {
        if (a.type == 0x80 && a.p[8] && a.p[9] == 0) {
            if (U64(a.p + 16) == 0) mftSize_ = static_cast<i64>(U64(a.p + 48));
            decodeRuns(a.p, a.len, mft_);
        }
        if (a.type == 0x20 && !a.p[8]) {  // Attributliste: MFT ist sehr zerstückelt
            const std::uint8_t* v = a.p + U16(a.p + 20);
            std::uint32_t vlen = U32(a.p + 16);
            for (std::uint32_t o = 0; o + 26 <= vlen;) {
                std::uint16_t rl = U16(v + o + 4);
                if (rl < 26) break;
                std::uint64_t ref = U64(v + o + 16) & kRefMask;
                if (U32(v + o) == 0x80 && ref != 0) extRecs.push_back(ref);
                o += rl;
            }
        }
    }
    std::sort(mft_.begin(), mft_.end(), [](const Extent& a, const Extent& b) { return a.fileOffset < b.fileOffset; });
    for (std::uint64_t er : extRecs) {
        std::vector<std::uint8_t> b;
        if (!readRecord(er, b) || std::memcmp(b.data(), "FILE", 4) != 0) continue;
        fixup(b.data());
        for (const Attr& a : attrs(b.data()))
            if (a.type == 0x80 && a.p[8] && a.p[9] == 0) decodeRuns(a.p, a.len, mft_);
    }
    std::sort(mft_.begin(), mft_.end(), [](const Extent& a, const Extent& b) { return a.fileOffset < b.fileOffset; });
    if (mftSize_ <= 0 || mft_.empty()) {
        cat_.notes.push_back("NTFS: MFT-Größe unbekannt.");
        return true;
    }

    std::uint64_t count = static_cast<std::uint64_t>(mftSize_ / recSize_);
    recs_.assign(static_cast<std::size_t>(count), RecInfo{});
    std::vector<std::uint8_t> chunk;
    const i64 chunkBytes = 1 << 20;
    for (const Extent& e : mft_) {
        if (e.diskOffset < 0) continue;
        for (i64 done = 0; done < e.length && e.fileOffset + done < mftSize_; done += chunkBytes) {
            i64 len = std::min({chunkBytes, e.length - done, mftSize_ - (e.fileOffset + done)});
            len -= len % recSize_;
            if (len <= 0) break;
            chunk.resize(static_cast<std::size_t>(len));
            i64 bad = disk_.read(e.diskOffset + done, chunk.data(), chunk.size());
            for (i64 r = 0; r < len; r += recSize_) {
                std::uint64_t nr = static_cast<std::uint64_t>((e.fileOffset + done + r) / recSize_);
                if (nr >= count) break;
                std::uint8_t* rec = chunk.data() + r;
                bool zero = rec[0] == 0 && rec[1] == 0 && rec[2] == 0 && rec[3] == 0;
                if (bad && zero) {
                    ++damagedRecords_;
                    continue;
                }
                parseRecord(nr, rec, false);
            }
            if (!tick_.tick("Lese Dateitabelle (MFT) ...", true)) return false;
        }
    }
    if (damagedRecords_)
        cat_.notes.push_back("NTFS: " + std::to_string(damagedRecords_) + " MFT-Einträge unlesbar (diese Dateien fehlen in der Liste).");

    // Ausgelagerte Dateinamen übernehmen
    {
        std::vector<int> bestRank(recs_.size(), 0);
        for (const auto& en : extNames_) {
            if (en.base >= recs_.size() || recs_[en.base].node < 0 || recs_[en.base].node == root_) continue;
            Node& n = cat_.nodes[static_cast<std::size_t>(recs_[en.base].node)];
            if (!n.name.empty() && bestRank[en.base] == 0) bestRank[en.base] = 4;  // Name aus dem Basis-Datensatz behalten
            if (en.rank > bestRank[en.base]) {
                bestRank[en.base] = en.rank;
                n.name = en.name;
                recs_[en.base].parentRef = en.parentRef;
            }
        }
        for (std::size_t nr = 0; nr < recs_.size(); ++nr) {
            std::int32_t idx = recs_[nr].node;
            if (idx >= 0 && idx != root_ && cat_.nodes[static_cast<std::size_t>(idx)].name.empty())
                cat_.nodes[static_cast<std::size_t>(idx)].name = "Datei_" + std::to_string(nr);
        }
    }

    // Datenstücke aus Erweiterungs-Datensätzen anhängen
    for (auto& ed : extData_) {
        if (ed.base >= recs_.size() || recs_[ed.base].node < 0 || recs_[ed.base].node == root_) continue;
        Node& n = cat_.nodes[static_cast<std::size_t>(recs_[ed.base].node)];
        if (n.isDir()) continue;
        if (ed.size >= 0) {
            n.size = ed.size;
            n.flags &= ~static_cast<std::uint32_t>(NodeTruncated);
            if (ed.compressed) {
                n.flags |= NodeCompressed;
                n.compUnit = ed.compUnit;
            }
            if (ed.encrypted) n.flags |= NodeEncrypted;
        }
        n.extents.insert(n.extents.end(), ed.extents.begin(), ed.extents.end());
        std::sort(n.extents.begin(), n.extents.end(), [](const Extent& a, const Extent& b) { return a.fileOffset < b.fileOffset; });
    }

    // Belegungs-Bitmap für gelöschte Dateien
    ClusterBitmap bm;
    if (bitmapSize_ > 0 && bitmapSize_ < (i64(512) << 20)) {
        bm.bits.resize(static_cast<std::size_t>(bitmapSize_));
        for (const Extent& e : bitmapExtents_) {
            if (e.diskOffset < 0 || e.fileOffset >= bitmapSize_) continue;
            disk_.read(e.diskOffset, bm.bits.data() + e.fileOffset,
                       static_cast<std::size_t>(std::min(e.length, bitmapSize_ - e.fileOffset)));
        }
        bm.valid = true;
    }

    // Baum verknüpfen
    std::int32_t orphanDir = -1;
    for (std::size_t nr = 0; nr < recs_.size(); ++nr) {
        const RecInfo& ri = recs_[nr];
        if (ri.node < 0 || ri.node == root_) continue;
        std::uint64_t pr = ri.parentRef & kRefMask;
        std::uint16_t pseq = static_cast<std::uint16_t>(ri.parentRef >> 48);
        std::int32_t parent = -1;
        if (pr == 5) {
            parent = root_;
        } else if (pr < recs_.size() && pr != nr && recs_[pr].node >= 0 && recs_[pr].dir) {
            const RecInfo& p = recs_[pr];
            // Sequenznummer passt, oder der Ordner wurde gelöscht (dabei steigt sie um 1)
            if (p.seq == pseq || (!p.used && static_cast<std::uint16_t>(pseq + 1) == p.seq) || pseq == 0) parent = p.node;
        } else if (pr < 24) {
            // gehört zu einem Systemordner ($Extend usw.) -> weglassen
            cat_.nodes[static_cast<std::size_t>(ri.node)].flags |= NodeDetached;
            continue;
        }
        if (parent < 0) {
            if (orphanDir < 0) {
                Node od;
                od.name = "Verwaiste Dateien (Ordner unbekannt)";
                od.flags = NodeDir | NodeVirtual;
                od.parent = root_;
                orphanDir = cat_.add(od);  // kann den Speicher der Knoten verschieben!
            }
            parent = orphanDir;
            cat_.nodes[static_cast<std::size_t>(ri.node)].flags |= NodeOrphan;
        }
        Node& n = cat_.nodes[static_cast<std::size_t>(ri.node)];  // erst nach dem Anlegen holen
        n.parent = parent;
        if ((n.flags & NodeDeleted) && bm.valid && !n.isDir()) {
            for (const Extent& e : n.extents) {
                if (e.diskOffset < 0) continue;
                i64 c0 = (e.diskOffset - volOff_) / cs_;
                for (i64 k = 0; k < e.length / cs_; ++k)
                    if (bm.used(static_cast<std::uint64_t>(c0 + k))) {
                        n.flags |= NodeOverwritten;
                        break;
                    }
                if (n.flags & NodeOverwritten) break;
            }
        }
    }
    // Ordner-Schleifen (kaputte Verweise) aufbrechen und Kinderlisten aufbauen
    for (std::size_t nr = 0; nr < recs_.size(); ++nr) {
        std::int32_t idx = recs_[nr].node;
        if (idx < 0 || idx == root_) continue;
        Node& n = cat_.nodes[static_cast<std::size_t>(idx)];
        if ((n.flags & NodeDetached) || n.parent < 0) continue;
        std::int32_t p = n.parent;
        int guard = 0;
        bool loop = false;
        while (p >= 0 && p != root_ && guard++ < 1024) {
            if (p == idx) {
                loop = true;
                break;
            }
            p = cat_.nodes[static_cast<std::size_t>(p)].parent;
        }
        if (loop || guard >= 1024) {
            if (orphanDir < 0) {
                Node od;
                od.name = "Verwaiste Dateien (Ordner unbekannt)";
                od.flags = NodeDir | NodeVirtual;
                od.parent = root_;
                orphanDir = cat_.add(od);  // verschiebt evtl. den Speicher -> Referenz neu holen
            }
            Node& m = cat_.nodes[static_cast<std::size_t>(idx)];
            m.parent = orphanDir;
            m.flags |= NodeOrphan;
        }
        cat_.nodes[static_cast<std::size_t>(cat_.nodes[static_cast<std::size_t>(idx)].parent)].children.push_back(idx);
    }
    // Alles unterhalb von Systemordnern ($Extend, $RmMetadata, $TxfLog ...) ebenfalls ausblenden
    std::vector<std::int32_t> stack;
    for (std::size_t nr = 0; nr < recs_.size(); ++nr) {
        std::int32_t idx = recs_[nr].node;
        if (idx >= 0 && idx != root_ && (cat_.nodes[static_cast<std::size_t>(idx)].flags & NodeDetached)) stack.push_back(idx);
    }
    while (!stack.empty()) {
        std::int32_t i = stack.back();
        stack.pop_back();
        for (std::int32_t c : cat_.nodes[static_cast<std::size_t>(i)].children) {
            if (cat_.nodes[static_cast<std::size_t>(c)].flags & NodeDetached) continue;
            cat_.nodes[static_cast<std::size_t>(c)].flags |= NodeDetached;
            stack.push_back(c);
        }
    }
    return true;
}

}  // namespace

bool ScanNtfs(Source& disk, i64 volOffset, i64, Catalog& cat, std::int32_t root, const ScanProgress& progress) {
    NtfsVolume v(disk, volOffset, cat, root, progress);
    return v.scan();
}

}  // namespace fsr

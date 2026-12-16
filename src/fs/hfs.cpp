// HFS+ / HFSX (Mac OS Extended, macOS bis 10.12, viele externe Mac- und Time-Machine-Platten).
//
// Gelesen wird der Katalog-B-Baum (alle Blätter der Reihe nach) und für stark zerstückelte
// Dateien der Extents-Überlauf-Baum. Feste Verknüpfungen (hard links) werden aufgelöst.
// Auch HFS+ in einer alten HFS-Hülle (Mac OS 8/9-Zeit) wird gefunden.
#include <algorithm>
#include <map>
#include <unordered_map>

#include "fs_internal.h"

namespace fsr {

namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

i64 HfsTimeToFileTime(u32 t) {
    if (t == 0) return 0;
    return (static_cast<i64>(t) - 2082844800LL + 11644473600LL) * 10000000LL;  // Sekunden seit 1904
}

struct Fork {
    u64 size = 0;
    u32 totalBlocks = 0;
    std::vector<std::pair<u32, u32>> ext;  // Startblock, Anzahl
};

Fork ParseFork(const u8* p) {
    Fork f;
    f.size = BE64(p);
    f.totalBlocks = BE32(p + 12);
    for (int i = 0; i < 8; ++i) {
        u32 s = BE32(p + 16 + i * 8), c = BE32(p + 20 + i * 8);
        if (c) f.ext.emplace_back(s, c);
    }
    return f;
}

std::string HfsName(const u8* p, std::size_t chars) {
    std::vector<std::uint16_t> w;
    for (std::size_t i = 0; i < chars; ++i)
        if (BE16(p + 2 * i)) w.push_back(BE16(p + 2 * i));  // NUL-Zeichen (private Ordner) weglassen
    std::string s = Utf16ToUtf8(w.data(), w.size());
    return s;
}

struct Entry {
    u32 parent, id;
    bool dir;
    std::string name;
    i64 crt, mod, acc;
    Fork data;
    u32 linkRef = 0;  // feste Verknüpfung: Nummer des iNode-Eintrags
    bool compressed = false;
    bool symlink = false;
};

class HfsReader {
public:
    HfsReader(Source& d, i64 off, i64 len, Catalog& c, std::int32_t root, const ScanProgress& p)
        : disk_(d), off_(off), len_(len), cat_(c), root_(root), tick_(p, c) {}
    bool run();

private:
    // Byte-Position innerhalb einer Datei (Fork) -> Datenträger
    i64 forkToDisk(const Fork& f, u64 pos) const {
        u64 block = pos / bs_;
        for (const auto& e : f.ext) {
            if (block < e.second) return off_ + static_cast<i64>((static_cast<u64>(e.first) + block) * bs_ + pos % bs_);
            block -= e.second;
        }
        return -1;
    }
    bool readNode(const Fork& f, u32 node, u32 nodeSize, std::vector<u8>& b) {
        b.assign(nodeSize, 0);
        u64 pos = static_cast<u64>(node) * nodeSize;
        for (u32 done = 0; done < nodeSize;) {  // Knoten kann über Extent-Grenzen gehen
            i64 d = forkToDisk(f, pos + done);
            if (d < 0) return false;
            u32 n = std::min<u32>(nodeSize - done, bs_ - static_cast<u32>((pos + done) % bs_));
            if (disk_.read(d, b.data() + done, n) >= static_cast<i64>(n)) return false;
            done += n;
        }
        return true;
    }
    // Alle Blatt-Datensätze eines B-Baums: visit(Schlüssel, Länge, Daten, Länge)
    template <class F>
    bool leaves(const Fork& f, F visit);
    void loadOverflow();

    Source& disk_;
    i64 off_, len_;
    Catalog& cat_;
    std::int32_t root_;
    ProgressTicker tick_;
    u32 bs_ = 0;
    Fork catalog_, extents_;
    std::map<std::pair<u32, u32>, std::vector<std::pair<u32, u32>>> overflow_;  // (Datei, Startblock) -> Extents
    std::size_t badNodes_ = 0;
};

template <class F>
bool HfsReader::leaves(const Fork& f, F visit) {
    std::vector<u8> h;
    if (!readNode(f, 0, 512, h)) return false;
    if (static_cast<std::int8_t>(h[8]) != 1) return false;  // Kopfknoten
    const u8* hr = h.data() + 14;
    u32 node = BE32(hr + 10);  // erstes Blatt
    const u16 nodeSize = BE16(hr + 18);
    const u32 total = BE32(hr + 22);
    if (nodeSize < 512 || nodeSize > 32768) return false;
    std::vector<u8> b;
    for (u32 guard = 0; node && guard <= total; ++guard) {
        if (!readNode(f, node, nodeSize, b)) {
            ++badNodes_;
            break;  // Kette unterbrochen
        }
        if (static_cast<std::int8_t>(b[8]) != -1) break;
        u16 nrec = BE16(b.data() + 10);
        for (u16 i = 0; i < nrec && 14 + 2u * (i + 1) <= nodeSize; ++i) {
            u16 ro = BE16(b.data() + nodeSize - 2 * (i + 1));
            u16 re = BE16(b.data() + nodeSize - 2 * (i + 2));
            if (ro < 14 || ro + 2 > nodeSize) continue;
            if (re <= ro || re > nodeSize) re = nodeSize;
            u16 kl = BE16(b.data() + ro);
            std::size_t dataOff = ro + 2 + kl;
            dataOff += dataOff & 1;
            if (dataOff > re) continue;
            visit(b.data() + ro + 2, static_cast<std::size_t>(kl), b.data() + dataOff, static_cast<std::size_t>(re - dataOff));
        }
        if (!tick_.tick("Lese Mac-Dateisystem (HFS+) ...")) return false;
        node = BE32(b.data());
    }
    return true;
}

void HfsReader::loadOverflow() {
    if (extents_.ext.empty()) return;
    leaves(extents_, [&](const u8* k, std::size_t kl, const u8* d, std::size_t dl) {
        if (kl < 10 || dl < 64 || k[0] != 0) return;  // nur Datenfork
        u32 file = BE32(k + 2), start = BE32(k + 6);
        auto& v = overflow_[{file, start}];
        for (int i = 0; i < 8; ++i) {
            u32 s = BE32(d + i * 8), c = BE32(d + 4 + i * 8);
            if (c) v.emplace_back(s, c);
        }
    });
}

bool HfsReader::run() {
    u8 vh[512];
    disk_.read(off_ + 1024, vh, sizeof vh);
    u16 sig = BE16(vh);
    if (sig == 0x4244 && BE16(vh + 0x7C) == 0x482B) {  // alte HFS-Hülle mit eingebettetem HFS+
        u32 alBlkSiz = BE32(vh + 0x14);
        u16 alBlSt = BE16(vh + 0x1C);
        u16 embStart = BE16(vh + 0x7E);
        off_ += static_cast<i64>(alBlSt) * 512 + static_cast<i64>(embStart) * alBlkSiz;
        disk_.read(off_ + 1024, vh, sizeof vh);
        sig = BE16(vh);
    }
    if (sig != 0x482B && sig != 0x4858) {
        if (sig == 0x4244) cat_.notes.push_back("Altes HFS-Dateisystem (Mac OS bis 8.1) – wird mitgesichert, Dateiliste nicht unterstützt.");
        return true;
    }
    bs_ = BE32(vh + 40);
    if (bs_ < 512 || bs_ > (1u << 20) || (bs_ & (bs_ - 1))) {
        cat_.notes.push_back("HFS+: ungültige Blockgröße.");
        return true;
    }
    extents_ = ParseFork(vh + 192);
    catalog_ = ParseFork(vh + 272);
    loadOverflow();
    // Katalog mit mehr als 8 Stücken: Rest aus dem Überlauf-Baum (Datei-ID 4)
    {
        u32 have = 0;
        for (auto& e : catalog_.ext) have += e.second;
        auto it = overflow_.find({4u, have});
        while (it != overflow_.end() && have < catalog_.totalBlocks) {
            for (auto& e : it->second) {
                catalog_.ext.push_back(e);
                have += e.second;
            }
            it = overflow_.find({4u, have});
        }
    }

    std::vector<Entry> entries;
    std::unordered_map<u32, std::size_t> dirIndex;  // Ordner-ID -> Eintrag
    bool ok = leaves(catalog_, [&](const u8* k, std::size_t kl, const u8* d, std::size_t dl) {
        if (kl < 6 || dl < 2) return;
        u32 parent = BE32(k);
        u16 nlen = BE16(k + 4);
        if (6 + 2u * nlen > kl) return;
        std::int16_t type = static_cast<std::int16_t>(BE16(d));
        if (type == 1 && dl >= 88) {  // Ordner
            Entry e{parent, BE32(d + 8), true, HfsName(k + 6, nlen), HfsTimeToFileTime(BE32(d + 12)),
                    HfsTimeToFileTime(BE32(d + 16)), HfsTimeToFileTime(BE32(d + 24)), {}, 0, false};
            dirIndex[e.id] = entries.size();
            entries.push_back(std::move(e));
        } else if (type == 2 && dl >= 248) {  // Datei
            Entry e{parent, BE32(d + 8), false, HfsName(k + 6, nlen), HfsTimeToFileTime(BE32(d + 12)),
                    HfsTimeToFileTime(BE32(d + 16)), HfsTimeToFileTime(BE32(d + 24)), ParseFork(d + 88), 0, false};
            if ((d[41] & 0x20)) e.compressed = true;  // UF_COMPRESSED
            if (std::memcmp(d + 48, "hlnkhfs+", 8) == 0) e.linkRef = BE32(d + 44);
            if (std::memcmp(d + 48, "slnkrhap", 8) == 0) e.symlink = true;
            entries.push_back(std::move(e));
        }
    });
    if (!ok && entries.empty()) {
        cat_.notes.push_back("HFS+: Katalog nicht lesbar – Tiefensuche verwenden.");
        return true;
    }

    // Überlauf-Extents anhängen, feste Verknüpfungen auflösen
    std::unordered_map<u32, std::size_t> inodeByNum;  // iNode<Nummer> im privaten Ordner
    u32 privDir = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        Entry& e = entries[i];
        if (e.dir && e.parent == 2 && e.name.size() > 4 && e.name.find("HFS+ Private Data") != std::string::npos) privDir = e.id;
        if (e.dir) continue;
        u32 have = 0;
        for (auto& x : e.data.ext) have += x.second;
        for (int guard = 0; have < e.data.totalBlocks && guard < 100000; ++guard) {
            auto it = overflow_.find({e.id, have});
            if (it == overflow_.end()) break;
            for (auto& x : it->second) {
                e.data.ext.push_back(x);
                have += x.second;
            }
        }
    }
    for (std::size_t i = 0; i < entries.size(); ++i)
        if (!entries[i].dir && privDir && entries[i].parent == privDir && entries[i].name.rfind("iNode", 0) == 0)
            inodeByNum[static_cast<u32>(std::strtoul(entries[i].name.c_str() + 5, nullptr, 10))] = i;

    // Name des Laufwerks = Name des Wurzelordners
    auto rootIt = dirIndex.find(2u);
    if (rootIt != dirIndex.end() && !entries[rootIt->second].name.empty())
        cat_.nodes[static_cast<std::size_t>(root_)].name += " \xE2\x80\x9E" + ComposeMacName(entries[rootIt->second].name) + "\xE2\x80\x9C";

    // Baum aufbauen (Wurzelordner hat die ID 2)
    std::unordered_map<u32, std::vector<std::size_t>> children;
    for (std::size_t i = 0; i < entries.size(); ++i) children[entries[i].parent].push_back(i);
    std::vector<std::pair<u32, std::int32_t>> queue = {{2u, root_}};
    std::unordered_map<u32, bool> done = {{2u, true}};
    for (std::size_t q = 0; q < queue.size(); ++q) {
        auto it = children.find(queue[q].first);
        if (it == children.end()) continue;
        for (std::size_t ci : it->second) {
            const Entry& e = entries[ci];
            if (e.dir && e.id == 2) continue;
            if (e.symlink) continue;
            Node n;
            n.name = ComposeMacName(e.name);
            n.parent = queue[q].second;
            n.created = e.crt;
            n.modified = e.mod;
            n.accessed = e.acc;
            if (queue[q].first == 2 &&
                (e.id == privDir || e.name.find("HFS+ Private Directory Data") != std::string::npos ||
                 e.name == ".journal" || e.name == ".journal_info_block" || e.name == ".fseventsd" ||
                 e.name == ".Spotlight-V100" || e.name == ".HFS+ Private Directory Data\r" ||
                 e.name.find("HFS+ Private Data") != std::string::npos))
                n.flags |= NodeDetached;
            if (cat_.nodes[static_cast<std::size_t>(queue[q].second)].flags & NodeDetached) n.flags |= NodeDetached;
            if (e.dir) {
                n.flags |= NodeDir;
                std::int32_t idx = cat_.add(n);
                if (!done[e.id]) {
                    done[e.id] = true;
                    queue.emplace_back(e.id, idx);
                }
                continue;
            }
            const Entry* src = &e;
            if (e.linkRef) {
                auto li = inodeByNum.find(e.linkRef);
                if (li != inodeByNum.end()) src = &entries[li->second];
            }
            n.size = static_cast<i64>(src->data.size);
            if (src->compressed) n.flags |= NodeMacCompressed;
            i64 pos = 0;
            for (auto& x : src->data.ext) {
                i64 len = static_cast<i64>(x.second) * bs_;
                AddExtent(n.extents, pos, off_ + static_cast<i64>(x.first) * bs_, len);
                pos += len;
            }
            if (pos < n.size && !(n.flags & NodeMacCompressed)) n.flags |= NodeTruncated;
            cat_.add(n);
        }
    }
    if (badNodes_)
        cat_.notes.push_back("HFS+: Teile des Katalogs unlesbar – einige Dateien fehlen evtl. in der Liste.");
    return true;
}

}  // namespace

bool ScanHfsPlus(Source& disk, i64 volOffset, i64 volSize, Catalog& cat, std::int32_t root, const ScanProgress& progress) {
    HfsReader r(disk, volOffset, volSize, cat, root, progress);
    return r.run();
}

}  // namespace fsr

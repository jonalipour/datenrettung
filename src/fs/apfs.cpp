// APFS (Apple File System, macOS ab 10.13): Container mit einem oder mehreren Volumes.
//
// Gelesen wird nur lesend und ohne Hilfe von macOS:
//   Container-Superblock -> neuester gültiger Prüfpunkt -> Objekt-Karte (omap)
//   -> Volume-Superblöcke -> Dateisystem-Baum (B-Baum) mit Inodes, Ordnereinträgen und Extents.
// FileVault-verschlüsselte Volumes werden erkannt und als nicht lesbar gemeldet.
// macOS-komprimierte Dateien (decmpfs) werden gekennzeichnet.
#include <algorithm>
#include <functional>
#include <unordered_map>
#include <unordered_set>

#include "fs_internal.h"

namespace fsr {

namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

constexpr u64 kOidMask = 0x0fffffffffffffffULL;
constexpr u32 kNxMagic = 0x4253584E;  // "NXSB"
constexpr u32 kApsbMagic = 0x42535041;  // "APSB"

i64 ApfsTimeToFileTime(u64 ns) {
    if (ns == 0) return 0;
    return static_cast<i64>(ns / 100) + 116444736000000000LL;
}

// Fletcher-64-Prüfsumme der APFS-Objekte (über alles ab Byte 8)
bool ChecksumOk(const u8* b, std::size_t n) {
    const u64 mod = 0xFFFFFFFFULL;
    u64 s1 = 0, s2 = 0;
    for (std::size_t i = 8; i + 4 <= n; i += 4) {
        s1 = (s1 + U32(b + i)) % mod;
        s2 = (s2 + s1) % mod;
    }
    u64 c1 = mod - ((s1 + s2) % mod);
    u64 c2 = mod - ((s1 + c1) % mod);
    return ((c2 << 32) | c1) == U64(b);
}

struct Inode {
    u64 parent = 0, priv = 0, size = 0, usize = 0;
    i64 crt = 0, mod = 0, acc = 0;
    u16 mode = 0;
    u32 bsd = 0;
    bool stream = false;
};

struct Drec {
    u64 parent, id;
    u16 type;
    std::string name;
};

struct FExt {
    u64 logical, len, phys;
};

using OMap = std::unordered_map<u64, std::pair<u64, u64>>;  // oid -> (xid, Blocknummer)

class ApfsReader {
public:
    ApfsReader(Source& d, i64 off, i64 len, Catalog& c, std::int32_t root, const ScanProgress& p)
        : disk_(d), off_(off), len_(len), cat_(c), root_(root), tick_(p, c) {}

    bool run();

private:
    bool readBlock(u64 paddr, std::vector<u8>& b, bool* bad = nullptr) {
        b.assign(bs_, 0);
        if (paddr == 0 && bs_ == 0) return false;
        if (blocks_ && paddr >= blocks_) return false;
        i64 r = disk_.read(off_ + static_cast<i64>(paddr) * bs_, b.data(), b.size());
        if (bad) *bad = r != 0;
        return r < static_cast<i64>(bs_);
    }

    using Visit = std::function<void(const u8* k, std::size_t kl, const u8* v, std::size_t vl)>;
    // B-Baum durchlaufen. omap != nullptr: Kinder sind virtuelle Objekte (über die omap auflösen).
    // fixedK/fixedV: feste Schlüssel-/Wertgröße (omap-Bäume), 0 = variabel.
    bool walk(u64 oid, const OMap* omap, std::size_t fixedK, std::size_t fixedV, int depth, const Visit& visit);
    bool loadOmap(u64 omapPaddr, u64 maxXid, OMap& out);
    bool resolve(const OMap& m, u64 oid, u64& paddr) const {
        auto it = m.find(oid);
        if (it == m.end()) return false;
        paddr = it->second.second;
        return true;
    }
    void readVolume(u64 apsbPaddr, std::size_t index);

    Source& disk_;
    i64 off_, len_;
    Catalog& cat_;
    std::int32_t root_;
    ProgressTicker tick_;
    u32 bs_ = 0;
    u64 blocks_ = 0, xid_ = 0;
    std::size_t badNodes_ = 0;
    int visibleVolumes_ = 0;
    std::unordered_set<u64> seen_;
};

bool ApfsReader::walk(u64 oid, const OMap* omap, std::size_t fixedK, std::size_t fixedV, int depth, const Visit& visit) {
    if (depth > 16) return true;
    u64 paddr = oid;
    if (omap && !resolve(*omap, oid, paddr)) {
        ++badNodes_;
        return true;
    }
    if (!seen_.insert(paddr).second) return true;  // Schleife (beschädigte Daten)
    std::vector<u8> b;
    if (!readBlock(paddr, b)) {
        ++badNodes_;
        return true;
    }
    u32 type = U32(b.data() + 24) & 0xFFFF;
    if (type != 2 && type != 3) {
        ++badNodes_;
        return true;
    }
    if (!tick_.tick("Lese Mac-Dateisystem (APFS) ...")) return false;
    const u16 flags = U16(b.data() + 32);
    const u32 nkeys = U32(b.data() + 36);
    const u16 tocOff = U16(b.data() + 40), tocLen = U16(b.data() + 42);
    const bool rootNode = flags & 1, leaf = flags & 2, fixed = flags & 4;
    const std::size_t tocBase = 56 + tocOff, keyBase = 56 + static_cast<std::size_t>(tocOff) + tocLen;
    const std::size_t valEnd = bs_ - (rootNode ? 40 : 0);
    if (keyBase > bs_ || valEnd > bs_ || nkeys > bs_) {
        ++badNodes_;
        return true;
    }
    for (u32 i = 0; i < nkeys; ++i) {
        std::size_t ko, kl, vo, vl;
        if (fixed) {
            if (tocBase + i * 4 + 4 > bs_) break;
            ko = U16(b.data() + tocBase + i * 4);
            vo = U16(b.data() + tocBase + i * 4 + 2);
            kl = fixedK ? fixedK : 16;
            vl = leaf ? (fixedV ? fixedV : 16) : 8;
        } else {
            if (tocBase + i * 8 + 8 > bs_) break;
            const u8* t = b.data() + tocBase + i * 8;
            ko = U16(t);
            kl = U16(t + 2);
            vo = U16(t + 4);
            vl = U16(t + 6);
        }
        if (vo == 0xFFFF || keyBase + ko + kl > bs_ || vo > valEnd || valEnd - vo + vl > bs_ || vo < vl) continue;
        const u8* k = b.data() + keyBase + ko;
        const u8* v = b.data() + valEnd - vo;
        if (leaf) {
            visit(k, kl, v, vl);
        } else if (vl >= 8) {
            if (!walk(U64(v), omap, fixedK, fixedV, depth + 1, visit)) return false;
        }
    }
    return true;
}

bool ApfsReader::loadOmap(u64 omapPaddr, u64 maxXid, OMap& out) {
    std::vector<u8> b;
    if (!readBlock(omapPaddr, b) || (U32(b.data() + 24) & 0xFFFF) != 0x0B) return false;
    u64 tree = U64(b.data() + 48);
    seen_.clear();
    return walk(tree, nullptr, 16, 16, 0, [&](const u8* k, std::size_t, const u8* v, std::size_t) {
        u64 oid = U64(k), xid = U64(k + 8);
        u32 fl = U32(v);
        if (xid > maxXid || (fl & 1)) return;  // neuer als der Prüfpunkt / gelöscht
        auto it = out.find(oid);
        if (it == out.end() || it->second.first < xid) out[oid] = {xid, U64(v + 8)};
    });
}

bool ApfsReader::run() {
    std::vector<u8> b(4096);
    disk_.read(off_, b.data(), b.size());
    if (U32(b.data() + 32) != kNxMagic) return true;
    bs_ = U32(b.data() + 36);
    if (bs_ < 4096 || bs_ > 65536 || (bs_ & (bs_ - 1))) {
        cat_.notes.push_back("APFS: ungültige Blockgröße.");
        return true;
    }
    blocks_ = U64(b.data() + 40);
    std::vector<u8> nx;
    readBlock(0, nx);
    // neuesten gültigen Container-Superblock im Prüfpunkt-Bereich suchen
    {
        u32 descBlocks = U32(nx.data() + 104);
        u64 descBase = U64(nx.data() + 112);
        if (!(descBlocks & 0x80000000u) && descBlocks < 100000) {
            u64 best = ChecksumOk(nx.data(), nx.size()) ? U64(nx.data() + 16) : 0;
            std::vector<u8> c;
            for (u32 i = 0; i < descBlocks; ++i) {
                if (!readBlock(descBase + i, c)) continue;
                if ((U32(c.data() + 24) & 0xFFFF) != 1 || U32(c.data() + 32) != kNxMagic) continue;
                if (!ChecksumOk(c.data(), c.size())) continue;
                if (U64(c.data() + 16) > best) {
                    best = U64(c.data() + 16);
                    nx = c;
                }
            }
        }
    }
    xid_ = U64(nx.data() + 16);
    OMap omap;
    if (!loadOmap(U64(nx.data() + 160), xid_, omap)) {
        cat_.notes.push_back("APFS: Objekt-Karte des Containers nicht lesbar – Tiefensuche verwenden.");
        return true;
    }
    u32 maxFs = std::min<u32>(U32(nx.data() + 180), 100);
    for (u32 i = 0; i < maxFs; ++i) {
        u64 fsOid = U64(nx.data() + 184 + 8 * i);
        if (!fsOid) continue;
        u64 paddr;
        if (!resolve(omap, fsOid, paddr)) {
            cat_.notes.push_back("APFS: Volume " + std::to_string(i + 1) + " nicht auffindbar.");
            continue;
        }
        readVolume(paddr, i);
        if (!tick_.tick("Lese Mac-Dateisystem (APFS) ...", true)) return false;
    }
    if (badNodes_)
        cat_.notes.push_back("APFS: " + std::to_string(badNodes_) +
                             " Verwaltungsblöcke unlesbar oder beschädigt – einige Dateien fehlen evtl. in der Liste.");
    return true;
}

void ApfsReader::readVolume(u64 apsbPaddr, std::size_t index) {
    std::vector<u8> sb;
    if (!readBlock(apsbPaddr, sb) || U32(sb.data() + 32) != kApsbMagic) {
        ++badNodes_;
        return;
    }
    std::string name(reinterpret_cast<const char*>(sb.data() + 704), 256);
    name = name.substr(0, name.find('\0'));
    if (name.empty()) name = "Volume " + std::to_string(index + 1);
    const u16 role = U16(sb.data() + 964);
    const u64 fsFlags = U64(sb.data() + 264);
    Node vn;
    vn.name = ComposeMacName(name);
    vn.flags = NodeDir | NodeVirtual;
    vn.parent = root_;
    // Hilfs-Volumes von macOS ausblenden (Start, Wiederherstellung, Auslagerung, Updates)
    if (role == 0x10 || role == 0x04 || role == 0x08 || role == 0xC0 || role == 0x20 || role == 0x80 ||
        role == 0x100 || role == 0x140)
        vn.flags |= NodeDetached;
    const bool encrypted = !(fsFlags & 1);
    if (encrypted) vn.name += " – FileVault-verschlüsselt (nicht lesbar)";
    std::int32_t volNode = cat_.add(vn);
    if (encrypted) {
        ++cat_.unreadableVolumes;
        if (!(cat_.nodes[static_cast<std::size_t>(volNode)].flags & NodeDetached))
            cat_.notes.push_back("APFS-Volume „" + name +
                                 "“ ist mit FileVault verschlüsselt. Es wird mitgesichert, die Dateien lassen sich hier "
                                 "aber nicht öffnen (nur auf einem Mac mit dem Kennwort).");
        return;
    }
    OMap vomap;
    if (!loadOmap(U64(sb.data() + 128), xid_, vomap)) {
        cat_.notes.push_back("APFS-Volume „" + name + "“: Objekt-Karte nicht lesbar.");
        return;
    }
    std::unordered_map<u64, Inode> inodes;
    std::vector<Drec> drecs;
    std::unordered_map<u64, std::vector<FExt>> exts;
    std::unordered_set<u64> compressed;
    seen_.clear();
    walk(U64(sb.data() + 136), &vomap, 0, 0, 0, [&](const u8* k, std::size_t kl, const u8* v, std::size_t vl) {
        if (kl < 8) return;
        const u64 hdr = U64(k), id = hdr & kOidMask;
        const unsigned type = static_cast<unsigned>(hdr >> 60);
        if (type == 3 && vl >= 92) {  // Inode
            Inode& in = inodes[id];
            in.parent = U64(v);
            in.priv = U64(v + 8);
            in.crt = ApfsTimeToFileTime(U64(v + 16));
            in.mod = ApfsTimeToFileTime(U64(v + 24));
            in.acc = ApfsTimeToFileTime(U64(v + 40));
            in.bsd = U32(v + 68);
            in.mode = U16(v + 80);
            in.usize = U64(v + 84);  // unkomprimierte Größe (bei macOS-Kompression)
            if (vl > 96) {  // Zusatzfelder (u.a. Datenstrom mit Dateigröße)
                const u8* x = v + 92;
                std::size_t num = U16(x), avail = vl - 92;
                std::size_t data = 4 + num * 4;
                for (std::size_t j = 0; j < num && 4 + j * 4 + 4 <= avail; ++j) {
                    u8 xt = x[4 + j * 4];
                    std::size_t xs = U16(x + 4 + j * 4 + 2);
                    if (data + xs > avail) break;
                    if (xt == 8 && xs >= 8) {
                        in.size = U64(x + data);
                        in.stream = true;
                    }
                    data += (xs + 7) & ~static_cast<std::size_t>(7);
                }
            }
        } else if (type == 9 && kl >= 10 && vl >= 18) {  // Ordnereintrag
            Drec d;
            d.parent = id;
            d.id = U64(v);
            d.type = U16(v + 16) & 0xF;
            std::size_t nl = U32(k + 8) & 0x3FF;
            if (kl >= 12 && 12 + nl == kl) {
                d.name.assign(reinterpret_cast<const char*>(k + 12), nl);
            } else {
                nl = U16(k + 8);
                if (10 + nl > kl) return;
                d.name.assign(reinterpret_cast<const char*>(k + 10), nl);
            }
            while (!d.name.empty() && d.name.back() == '\0') d.name.pop_back();
            drecs.push_back(std::move(d));
        } else if (type == 8 && kl >= 16 && vl >= 16) {  // Datei-Extent
            exts[id].push_back(FExt{U64(k + 8), U64(v) & 0x00FFFFFFFFFFFFFFULL, U64(v + 8)});
        } else if (type == 4 && kl >= 10) {  // erweitertes Attribut
            std::size_t nl = U16(k + 8);
            if (10 + nl <= kl && nl >= 17 && std::memcmp(k + 10, "com.apple.decmpfs", 17) == 0) compressed.insert(id);
        }
    });

    // Baum aufbauen: vom Wurzelordner (Inode 2) aus, Eltern vor Kindern
    std::unordered_map<u64, std::vector<std::size_t>> children;
    for (std::size_t i = 0; i < drecs.size(); ++i) children[drecs[i].parent].push_back(i);
    std::vector<std::pair<u64, std::int32_t>> queue = {{2, volNode}};
    std::unordered_set<u64> doneDirs = {2};
    std::size_t files = 0;
    for (std::size_t q = 0; q < queue.size(); ++q) {
        auto it = children.find(queue[q].first);
        if (it == children.end()) continue;
        for (std::size_t di : it->second) {
            const Drec& d = drecs[di];
            auto in = inodes.find(d.id);
            const u16 fmt = in != inodes.end() ? (in->second.mode & 0xF000) : 0;
            const bool isDir = d.type == 4 || fmt == 0x4000;
            const bool isFile = d.type == 8 || fmt == 0x8000;
            if (!isDir && !isFile) continue;  // Verknüpfungen, Geräte usw.
            Node n;
            n.name = ComposeMacName(d.name);
            n.parent = queue[q].second;
            if (in != inodes.end()) {
                n.created = in->second.crt;
                n.modified = in->second.mod;
                n.accessed = in->second.acc;
                if (n.name.size() > 0 && n.name[0] == '.' && (in->second.bsd & 0x8000)) n.flags |= NodeHidden;
            }
            if (queue[q].first == 2 &&
                (d.name == ".fseventsd" || d.name == ".Spotlight-V100" || d.name == ".DocumentRevisions-V100" ||
                 d.name == ".TemporaryItems" || d.name == ".PKInstallSandboxManager-SystemSoftware"))
                n.flags |= NodeDetached;
            if (cat_.nodes[static_cast<std::size_t>(queue[q].second)].flags & NodeDetached) n.flags |= NodeDetached;
            if (isDir) {
                n.flags |= NodeDir;
                std::int32_t idx = cat_.add(n);
                if (doneDirs.insert(d.id).second) queue.emplace_back(d.id, idx);
                continue;
            }
            if (in != inodes.end()) {
                const Inode& fi = in->second;
                n.size = static_cast<i64>(fi.size);
                if ((fi.bsd & 0x20) || compressed.count(d.id)) {
                    n.flags |= NodeMacCompressed;
                    if (!fi.stream) n.size = static_cast<i64>(fi.usize);
                }
                auto ex = exts.find(fi.priv ? fi.priv : d.id);
                if (ex != exts.end()) {
                    auto& v = ex->second;
                    std::sort(v.begin(), v.end(), [](const FExt& a, const FExt& b) { return a.logical < b.logical; });
                    for (const FExt& e : v) {
                        i64 diskOff = e.phys ? off_ + static_cast<i64>(e.phys) * bs_ : -1;
                        AddExtent(n.extents, static_cast<i64>(e.logical), diskOff, static_cast<i64>(e.len));
                    }
                } else if (n.size > 0 && !(n.flags & NodeMacCompressed)) {
                    n.flags |= NodeTruncated;
                }
            }
            cat_.add(n);
            if (!(n.flags & NodeDetached)) ++files;
            if (!tick_.tick("Lese Mac-Dateisystem (APFS) ...")) return;
        }
    }
    if (!(cat_.nodes[static_cast<std::size_t>(volNode)].flags & NodeDetached)) ++visibleVolumes_;
    if (inodes.empty() && drecs.empty())
        cat_.notes.push_back("APFS-Volume „" + name + "“: Dateiliste nicht lesbar – Tiefensuche verwenden.");
}

}  // namespace

bool ScanApfs(Source& disk, i64 volOffset, i64 volSize, Catalog& cat, std::int32_t root, const ScanProgress& progress) {
    ApfsReader r(disk, volOffset, volSize, cat, root, progress);
    return r.run();
}

// Häufige zerlegte Zeichen (Buchstabe + kombinierendes Zeichen) zu einem Zeichen zusammensetzen.
std::string ComposeMacName(const std::string& s) {
    // Tabelle: Basisbuchstabe, kombinierendes Zeichen (U+03xx, als zweites UTF-8-Byte), Ergebnis
    struct C {
        char base;
        u8 mark;  // 0x80 = U+0300 ... (zweites Byte von CC xx)
        const char* out;
    };
    static const C tab[] = {
        {'a', 0x88, "ä"}, {'o', 0x88, "ö"}, {'u', 0x88, "ü"}, {'A', 0x88, "Ä"}, {'O', 0x88, "Ö"}, {'U', 0x88, "Ü"},
        {'e', 0x88, "ë"}, {'i', 0x88, "ï"}, {'y', 0x88, "ÿ"}, {'E', 0x88, "Ë"}, {'I', 0x88, "Ï"},
        {'a', 0x81, "á"}, {'e', 0x81, "é"}, {'i', 0x81, "í"}, {'o', 0x81, "ó"}, {'u', 0x81, "ú"}, {'E', 0x81, "É"},
        {'a', 0x80, "à"}, {'e', 0x80, "è"}, {'i', 0x80, "ì"}, {'o', 0x80, "ò"}, {'u', 0x80, "ù"},
        {'a', 0x82, "â"}, {'e', 0x82, "ê"}, {'i', 0x82, "î"}, {'o', 0x82, "ô"}, {'u', 0x82, "û"},
        {'n', 0x83, "ñ"}, {'N', 0x83, "Ñ"}, {'a', 0x83, "ã"}, {'o', 0x83, "õ"}, {'c', 0xA7, "ç"}, {'C', 0xA7, "Ç"},
        {'a', 0x8A, "å"}, {'A', 0x8A, "Å"},
    };
    std::string r;
    r.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (i + 2 < s.size() && static_cast<u8>(s[i + 1]) == 0xCC) {
            bool done = false;
            for (const C& c : tab)
                if (c.base == s[i] && c.mark == static_cast<u8>(s[i + 2])) {
                    r += c.out;
                    i += 2;
                    done = true;
                    break;
                }
            if (done) continue;
        }
        r += s[i];
    }
    return r;
}

}  // namespace fsr

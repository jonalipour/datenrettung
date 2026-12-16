// Tests der Dateisystem-Leser mit echten (kleinen) Datenträger-Abbildern aus tests/data.
// Jede Testdatei enthält ein Prüfmuster: Byte i = (fnv1a(dateiname) + i*131) & 255.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>

#include "../src/fs/bitlocker.h"
#include "../src/fs/catalog.h"

using namespace fsr;

static int g_fail = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            std::printf("FEHLER %s:%d: %s\n", __FILE__, __LINE__, #c);    \
            ++g_fail;                                                    \
        }                                                                \
    } while (0)

// Abbild im Speicher (Datei enthält nur die nicht-leeren 4-KB-Blöcke)
class MemSource : public Source {
public:
    bool load(const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        std::uint64_t size = 0;
        in.read(reinterpret_cast<char*>(&size), 8);
        data_.assign(size, 0);
        std::uint64_t off;
        while (in.read(reinterpret_cast<char*>(&off), 8)) {
            if (off + 4096 > size) break;
            in.read(reinterpret_cast<char*>(&data_[off]), 4096);
        }
        return true;
    }
    rescue::RangeMap bad;
    i64 read(i64 off, void* buf, std::size_t len) override {
        auto* b = static_cast<std::uint8_t*>(buf);
        std::memset(b, 0, len);
        i64 n = 0;
        for (std::size_t i = 0; i < len; ++i) {
            i64 p = off + static_cast<i64>(i);
            if (p < 0 || p >= static_cast<i64>(data_.size())) {
                ++n;
                continue;
            }
            b[i] = data_[static_cast<std::size_t>(p)];
        }
        bad.forEachIn(off, off + static_cast<i64>(len), [&](i64 s, i64 e) {
            std::memset(b + (s - off), 0, static_cast<std::size_t>(e - s));
            n += e - s;
        });
        return n;
    }
    i64 size() const override { return static_cast<i64>(data_.size()); }
    void poke(i64 off, const void* d, std::size_t len) {
        std::memcpy(&data_[static_cast<std::size_t>(off)], d, len);
    }

private:
    std::vector<std::uint8_t> data_;
};

static bool PatternOk(const Node& n, Source& src) {
    std::uint32_t h = 2166136261u;
    for (unsigned char c : n.name) h = (h ^ c) * 16777619u;
    bool ok = true;
    i64 total = 0;
    i64 bad = ExtractNode(src, n, [&](i64 off, const void* d, std::size_t len) {
        const auto* p = static_cast<const std::uint8_t*>(d);
        for (std::size_t i = 0; i < len; ++i)
            if (p[i] != static_cast<std::uint8_t>(h + static_cast<std::uint32_t>(off + static_cast<i64>(i)) * 131u)) ok = false;
        total += static_cast<i64>(len);
        return true;
    });
    return ok && bad == 0 && total == n.size;
}

static void TestImage(const std::string& dir, const char* file, const char* fsName) {
    std::printf("-- %s\n", file);
    MemSource src;
    if (!src.load(dir + "/" + file)) {
        std::printf("FEHLER: %s fehlt\n", file);
        ++g_fail;
        return;
    }
    Catalog cat;
    CHECK(ScanDisk(src, cat, nullptr));
    CHECK(cat.roots.size() == 1);
    if (cat.roots.empty()) return;
    CHECK(cat.nodes[static_cast<std::size_t>(cat.roots[0])].name.find(fsName) != std::string::npos);

    const std::map<std::string, i64> expected = {
        {"DCIM\\100CANON\\IMG_0001.JPG", 70000},
        {"DCIM\\100CANON\\IMG_0002.JPG", 33333},
        {"Urlaub Köln\\Tag 1\\Strand äöü ß – langer Name.jpg", 123457},
        {"Dokumente\\notiz.txt", 100},
        {"Dokumente\\leer.txt", 0},
        {"a\\b\\c\\tief.pdf", 5000},
        {"zerstueckelt.mov", 60000},
        {"frag2.bin", 20000},
    };
    std::size_t found = 0;
    bool deletedFound = false;
    for (std::size_t i = 0; i < cat.nodes.size(); ++i) {
        const Node& n = cat.nodes[i];
        if (n.isDir() || (n.flags & NodeDetached)) continue;
        std::string p = cat.path(static_cast<std::int32_t>(i));
        p = p.substr(p.find('\\') + 1);  // ohne Partitionsnamen
        if (n.flags & NodeDeleted) {
            if (n.name.find("ELOESCHT.JPG") != std::string::npos) {
                deletedFound = true;
                // Name bei FAT nur mit LFN vollständig; Inhalt muss stimmen, wenn der Name stimmt
                if (n.name == "GELOESCHT.JPG") CHECK(PatternOk(n, src));
                CHECK(n.category == CatImage);
            }
            continue;
        }
        auto it = expected.find(p);
        if (it == expected.end()) continue;
        ++found;
        CHECK(n.size == it->second);
        if (!PatternOk(n, src)) {
            std::printf("  Inhalt falsch: %s\n", p.c_str());
            ++g_fail;
        }
    }
    CHECK(found == expected.size());
    CHECK(deletedFound);

    // Defekter Bereich mitten in einer Datei -> genau diese Datei ist betroffen
    for (const Node& n : cat.nodes) {
        if (n.name == "Strand äöü ß – langer Name.jpg" && !n.extents.empty()) {
            i64 at = n.extents[0].diskOffset + 4096;
            src.bad.add(at, at + 512);
            CHECK(BytesInRanges(n, src.bad) == 512);
            CHECK(!PatternOk(n, src));
            src.bad.clear();
        }
    }
}

static void TestCarve(const std::string& dir) {
    std::printf("-- Tiefensuche (carve.blk)\n");
    MemSource src;
    if (!src.load(dir + "/carve.blk")) {
        std::printf("FEHLER: carve.blk fehlt\n");
        ++g_fail;
        return;
    }
    Catalog cat;
    CHECK(ScanDisk(src, cat, nullptr));
    CHECK(cat.fileCount() == 0);
    bool diag = false;
    for (auto& n : cat.notes)
        if (n.find("Stichprobe") != std::string::npos) diag = true;
    CHECK(diag);  // ohne Dateisystem gibt es eine Diagnose
    CHECK(CarveDisk(src, nullptr, cat, nullptr));
    std::ifstream ex(dir + "/carve_expected.txt");
    std::string ext;
    long long size;
    std::string hash;
    int expected = 0, matched = 0;
    bool exifName = false;
    while (ex >> ext >> size >> hash) {
        ++expected;
        bool ok = false;
        for (const Node& n : cat.nodes) {
            if (n.isDir() || n.size != size) continue;
            std::uint64_t h = 0xcbf29ce484222325ULL;
            ExtractNode(src, n, [&](i64, const void* d, std::size_t len) {
                const auto* p = static_cast<const std::uint8_t*>(d);
                for (std::size_t i = 0; i < len; ++i) h = (h ^ p[i]) * 0x100000001b3ULL;
                return true;
            });
            char hx[17];
            std::snprintf(hx, sizeof hx, "%016llx", static_cast<unsigned long long>(h));
            if (hash == hx) {
                ok = true;
                if (n.name.find("2024-07-01 15-30-12") != std::string::npos) exifName = true;
            }
        }
        if (ok) ++matched;
        else std::printf("  nicht gefunden: %s (%lld Byte)\n", ext.c_str(), size);
    }
    CHECK(expected == 11 && matched == expected);
    CHECK(exifName);  // Foto nach Aufnahmedatum benannt
    std::size_t files = cat.fileCount();
    if (files != static_cast<std::size_t>(expected)) std::printf("  Hinweis: %zu Funde statt %d\n", files, expected);
    CHECK(files == static_cast<std::size_t>(expected));
}

// Regressionen aus Tests mit echten Datenträgern
static void TestRegressions(const std::string& dir) {
    std::printf("-- NTFS: Daten und Dateiname in Erweiterungs-Datensätzen (ntfs_attrlist.blk)\n");
    {
        MemSource src;
        CHECK(src.load(dir + "/ntfs_attrlist.blk"));
        Catalog cat;
        CHECK(ScanDisk(src, cat, nullptr));
        bool found = false;
        for (const Node& n : cat.nodes) {
            if (n.name != "zerstueckelt.log") continue;
            found = true;
            CHECK(n.size == 1100000);
            CHECK(n.extents.size() > 100);  // wirklich stark zerstückelt
            std::string want;
            for (int i = 0; want.size() < 1100000; ++i) {
                char line[64];
                std::snprintf(line, sizeof line, "Zeile %06d der stark zerstueckelten Datei\n", i);
                want += line;
            }
            want.resize(1100000);
            std::string got(static_cast<std::size_t>(n.size), '\0');
            i64 bad = ExtractNode(src, n, [&](i64 off, const void* d, std::size_t len) {
                std::memcpy(&got[static_cast<std::size_t>(off)], d, len);
                return true;
            });
            CHECK(bad == 0 && got == want);
        }
        CHECK(found);
        for (const Node& n : cat.nodes)  // keine Windows-Systemdateien in der Liste
            if (!(n.flags & NodeDetached)) CHECK(n.name.empty() || n.name[0] != '$');
    }
    std::printf("-- Tiefensuche: keine Funde innerhalb bekannter Dateien (fat32.blk)\n");
    {
        // Kamera-Fotos tragen ein eingebettetes Vorschaubild (eigenes JPEG). Das darf
        // nicht als zusätzlicher Fund auftauchen, wenn das Foto schon bekannt ist.
        MemSource src;
        CHECK(src.load(dir + "/fat32.blk"));
        Catalog cat;
        CHECK(ScanDisk(src, cat, nullptr));
        i64 inner = -1;
        for (const Node& n : cat.nodes)
            if (!n.isDir() && !(n.flags & NodeDeleted) && n.size > 100000 && !n.extents.empty() &&
                n.extents[0].length >= 8192)
                inner = n.extents[0].diskOffset + 4096;
        CHECK(inner > 0);
        const std::uint8_t jpg[] = {0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x04, 0x00, 0x00, 0xFF, 0xD9};
        std::vector<std::uint8_t> blk(600, 0);
        std::memcpy(blk.data(), jpg, sizeof jpg);
        if (inner > 0) src.poke(inner, blk.data(), blk.size());
        // freier Bereich am Ende: dieser Fund muss bleiben
        i64 freeOff = (src.size() / 512 - 64) * 512;
        src.poke(freeOff, blk.data(), blk.size());
        CHECK(CarveDisk(src, nullptr, cat, nullptr));
        bool innerHit = false, freeHit = false;
        for (const Node& n : cat.nodes) {
            if (n.isDir() || n.extents.empty() || n.name.find("Sektor") == std::string::npos) continue;
            if (n.extents[0].diskOffset == inner) innerHit = true;
            if (n.extents[0].diskOffset == freeOff) freeHit = true;
        }
        CHECK(!innerHit);
        CHECK(freeHit);
    }
    std::printf("-- Erweiterte Partition mit zwei logischen Laufwerken (extpart.blk)\n");
    {
        MemSource src;
        CHECK(src.load(dir + "/extpart.blk"));
        Catalog cat;
        CHECK(ScanDisk(src, cat, nullptr));
        CHECK(cat.roots.size() == 4);
        int files = 0;
        for (const Node& n : cat.nodes)
            if (!n.isDir() && n.name.rfind("p", 0) == 0 && n.name.find(".txt") != std::string::npos) ++files;
        CHECK(files == 4);
    }
}

static std::string HexBytes(const std::uint8_t* p, int n) {
    std::string r;
    char b[3];
    for (int i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, "%02x", p[i]);
        r += b;
    }
    return r;
}

static std::uint64_t Fnv(Source& src, const Node& n) {
    std::uint64_t h = 0xcbf29ce484222325ULL;
    ExtractNode(src, n, [&](i64, const void* d, std::size_t len) {
        const auto* p = static_cast<const std::uint8_t*>(d);
        for (std::size_t i = 0; i < len; ++i) h = (h ^ p[i]) * 0x100000001b3ULL;
        return true;
    });
    return h;
}

// Zusammengesetzte Platte: Stücke einer anderen Quelle an beliebige Stellen gelegt, Rest Nullen
class PieceSource : public Source {
public:
    struct Piece {
        i64 dst;
        Source* src;
        i64 srcOff, len;
    };
    PieceSource(i64 size, std::vector<Piece> p) : size_(size), pieces_(std::move(p)) {}
    i64 read(i64 off, void* buf, std::size_t len) override {
        auto* b = static_cast<std::uint8_t*>(buf);
        std::memset(b, 0, len);
        for (const Piece& p : pieces_) {
            i64 a = std::max(off, p.dst), z = std::min(off + static_cast<i64>(len), p.dst + p.len);
            if (z > a) p.src->read(p.srcOff + (a - p.dst), b + (a - off), static_cast<std::size_t>(z - a));
        }
        for (const auto& pt : patches_)
            if (pt.first >= off && pt.first + 8 <= off + static_cast<i64>(len))
                std::memcpy(b + (pt.first - off), &pt.second, 8);
        return 0;
    }
    i64 size() const override { return size_; }
    void patch64(i64 off, std::uint64_t v) { patches_.emplace_back(off, v); }

private:
    i64 size_;
    std::vector<Piece> pieces_;
    std::vector<std::pair<i64, std::uint64_t>> patches_;
};

// BitLocker: Krypto-Bausteine, Laufwerk nach "clean" finden, entsperren, Dateien lesen
static void TestBitLocker(const std::string& dir) {
    std::printf("-- Krypto (FIPS-197, SHA-256, IEEE 1619)\n");
    {
        std::uint8_t k[32], pt[16], o[16];
        for (int i = 0; i < 32; ++i) k[i] = static_cast<std::uint8_t>(i);
        for (int i = 0; i < 16; ++i) pt[i] = static_cast<std::uint8_t>(i * 0x11);
        Aes a;
        CHECK(a.setKey(k, 16));
        a.encrypt(pt, o);
        CHECK(HexBytes(o, 16) == "69c4e0d86a7b0430d8cdb78070b4c55a");
        a.decrypt(o, o);
        CHECK(std::memcmp(o, pt, 16) == 0);
        CHECK(a.setKey(k, 32));
        a.encrypt(pt, o);
        CHECK(HexBytes(o, 16) == "8ea2b7ca516745bfeafc49904b496089");
        a.decrypt(o, o);
        CHECK(std::memcmp(o, pt, 16) == 0);
        Sha256 h;
        h.update("abc", 3);
        std::uint8_t d[32];
        h.final(d);
        CHECK(HexBytes(d, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        std::uint8_t z[16] = {};
        Aes x1, x2;
        x1.setKey(z, 16);
        x2.setKey(z, 16);
        std::uint8_t c[32] = {0x91, 0x7c, 0xf6, 0x9e, 0xbd, 0x68, 0xb2, 0xec, 0x9b, 0x9f, 0xe9, 0xa3, 0xea, 0xdd, 0xa6, 0x92,
                              0xcd, 0x43, 0xd2, 0xf5, 0x95, 0x98, 0xed, 0x85, 0x8c, 0x02, 0xc2, 0x65, 0x2f, 0xbf, 0x92, 0x2e};
        XtsDecryptSector(x1, x2, 0, c, 32);
        CHECK(HexBytes(c, 32) == std::string(64, '0'));
        std::uint8_t rk[16];
        CHECK(ParseRecoveryKey("235818-357951-253979-013365-241120-245575-342914-591910", rk));
        CHECK(ParseRecoveryKey("235818 357951 253979 013365 241120 245575 342914 591910", rk));
        CHECK(!ParseRecoveryKey("235818-357951-253979-013365-241120-245575-342914-591911", rk));
    }
    std::printf("-- BitLocker nach \"clean\" (bitlocker_clean.blk)\n");
    MemSource src;
    if (!src.load(dir + "/bitlocker_clean.blk")) {
        std::printf("FEHLER: bitlocker_clean.blk fehlt\n");
        ++g_fail;
        return;
    }
    const std::string rp = "235818-357951-253979-013365-241120-245575-342914-591910";
    {
        // ohne Schlüssel: beide Partitionen ohne Tabelle gefunden, BitLocker als gesperrt gemeldet
        Catalog cat;
        CHECK(ScanDisk(src, cat, nullptr));
        CHECK(cat.roots.size() == 2);
        CHECK(cat.locked.size() == 1);
        if (!cat.locked.empty()) {
            CHECK(cat.locked[0].offset == 16 * 1024 * 1024);
            CHECK(cat.locked[0].recoveryKey && cat.locked[0].password);
            // ID laut cryptsetup images.conf (RP_VMK_GUID), so wie Windows sie anzeigt
            CHECK(cat.locked[0].recoveryKeyIds.size() == 1 &&
                  cat.locked[0].recoveryKeyIds[0] == "64311DEA-4587-4029-924A-BA299647998E");
            CHECK(cat.locked[0].guid == "8f595209-f5b9-49a0-85d4-cb8f80258c27");
            CHECK(cat.nodes[static_cast<std::size_t>(cat.locked[0].root)].flags & NodeLocked);
        }
        CHECK(cat.fileCount() == 1);  // nur zweite.txt auf der FAT-Partition
    }
    BitLockerInfo info;
    std::string why;
    CHECK(ReadBitLockerInfo(src, 16 * 1024 * 1024, info, &why));
    CHECK(info.method == 0x8004 && info.volumeSize == 104857600);
    CHECK(!UnlockBitLocker(info, "falsches Kennwort", &why) && why.find("passt nicht") != std::string::npos);
    CHECK(!UnlockBitLocker(info, "235818-357951-253979-013365-241120-245575-342914-591911", &why) &&
          why.find("Block 8") != std::string::npos);
    CHECK(UnlockBitLocker(info, "anaconda", &why) != nullptr);  // Kennwort-Schutz
    {
        // mit Wiederherstellungsschlüssel: Dateien bitgenau, auch die gelöschte
        AddBitLockerSecret(rp);
        Catalog cat;
        CHECK(ScanDisk(src, cat, nullptr));
        CHECK(cat.locked.empty());
        std::ifstream ex(dir + "/bitlocker_expected.txt");
        std::string line;
        int expected = 0, matched = 0;
        while (std::getline(ex, line)) {
            std::size_t t1 = line.find('\t'), t2 = line.rfind('\t');
            if (t1 == std::string::npos || t2 == t1) continue;
            std::string rel = line.substr(0, t1);
            long long size = std::stoll(line.substr(t1 + 1, t2 - t1 - 1));
            std::string hash = line.substr(t2 + 1);
            ++expected;
            for (std::size_t i = 0; i < cat.nodes.size(); ++i) {
                std::string p = cat.path(static_cast<std::int32_t>(i));
                if (p.size() < rel.size() || p.compare(p.size() - rel.size(), rel.size(), rel) != 0) continue;
                char hx[17];
                std::snprintf(hx, sizeof hx, "%016llx", static_cast<unsigned long long>(Fnv(src, cat.nodes[i])));
                if (cat.nodes[i].size == size && hash == hx) ++matched;
                else std::printf("  falscher Inhalt: %s\n", rel.c_str());
            }
        }
        CHECK(expected == 3 && matched == expected);
        bool deleted = false;
        for (const Node& n : cat.nodes)
            if (n.name == "gelöscht.txt" && (n.flags & NodeDeleted)) {
                std::string got;
                ExtractNode(src, n, [&](i64, const void* d, std::size_t len) {
                    got.append(static_cast<const char*>(d), len);
                    return true;
                });
                deleted = got.rfind("Diese Datei wird gelöscht\n", 0) == 0 && got.size() == 8100;
            }
        CHECK(deleted);
        // Veraltete Größe in den BitLocker-Daten (Partition später verkleinert): die dahinter
        // liegende Partition (hier bei 300 MB) darf nicht verdeckt werden.
        {
            const i64 mb = 1024 * 1024;
            PieceSource disk(700 * mb, {{0, &src, 0, 117 * mb}, {300 * mb, &src, 117 * mb, 16 * mb}});
            for (int i = 0; i < 3; ++i) disk.patch64(16 * mb + info.meta[i] + 16, 600ull * mb);
            Catalog c2;
            CHECK(ScanDisk(disk, c2, nullptr));  // Schlüssel ist schon eingegeben (oben)
            bool second = false;
            for (std::int32_t r : c2.roots)
                if (c2.nodes[static_cast<std::size_t>(r)].name.find("FAT16") != std::string::npos) second = true;
            CHECK(c2.roots.size() == 2 && second);
            for (std::int32_t r : c2.roots)
                if (c2.nodes[static_cast<std::size_t>(r)].name.find("BitLocker") != std::string::npos)
                    CHECK(c2.nodes[static_cast<std::size_t>(r)].name.find("100,0 MB") != std::string::npos);
        }
        // Rohdaten bleiben verschlüsselt: ohne Entschlüsselung kein NTFS-Bootsektor im Abbild
        std::uint8_t raw[512];
        src.read(16 * 1024 * 1024, raw, sizeof raw);
        CHECK(std::memcmp(raw + 3, "-FVE-FS-", 8) == 0);
    }
}

// Mac-Platten: Testabbilder aus dfvfs (log2timeline, Apache-2.0), mit macOS erzeugt.
// Erwartete Inhalte gegen The Sleuth Kit (icat) geprüft.
static void TestMac(const std::string& dir) {
    struct Want {
        const char* name;
        i64 size;
        const char* fnv;
    };
    const Want want[] = {{"a_file", 53, "7dd7b41a1b7a8126"},
                         {"passwords.txt", 116, "9eb83674bb4aa52b"},
                         {"another_file", 22, "5bc0aa0b7152e572"}};
    for (const char* img : {"mac_apfs.blk", "mac_hfsplus.blk", "mac_apm_hfsplus.blk"}) {
        std::printf("-- Mac (%s)\n", img);
        MemSource src;
        if (!src.load(dir + "/" + img)) {
            std::printf("FEHLER: %s fehlt\n", img);
            ++g_fail;
            continue;
        }
        Catalog cat;
        CHECK(ScanDisk(src, cat, nullptr));
        int matched = 0, visible = 0;
        for (std::size_t i = 0; i < cat.nodes.size(); ++i) {
            const Node& n = cat.nodes[i];
            if (n.isDir() || (n.flags & NodeDetached)) continue;
            bool hidden = false;  // Unterordner von ausgeblendeten Systemordnern
            for (std::int32_t p = n.parent; p >= 0; p = cat.nodes[static_cast<std::size_t>(p)].parent)
                if (cat.nodes[static_cast<std::size_t>(p)].flags & NodeDetached) hidden = true;
            if (hidden) continue;
            ++visible;
            for (const Want& w : want) {
                if (n.name != w.name) continue;
                char hx[17];
                std::snprintf(hx, sizeof hx, "%016llx", static_cast<unsigned long long>(Fnv(src, n)));
                if (n.size == w.size && std::string(hx) == w.fnv) ++matched;
                else std::printf("  falsch: %s\n", w.name);
            }
        }
        CHECK(matched == 3);
        // + a_resourcefork (leer, fehlt im APM-Abbild); Systemdateien (.fseventsd) ausgeblendet, Verknüpfung weggelassen
        CHECK(visible == (std::string(img) == "mac_apm_hfsplus.blk" ? 3 : 4));
        bool dirOk = false;
        for (std::size_t i = 0; i < cat.nodes.size(); ++i)
            if (cat.nodes[i].name == "a_file")
                dirOk = cat.nodes[static_cast<std::size_t>(cat.nodes[i].parent)].name == "a_directory";
        CHECK(dirOk);
    }
    std::printf("-- Mac: APFS mit FileVault (mac_apfs_filevault.blk)\n");
    {
        MemSource src;
        CHECK(src.load(dir + "/mac_apfs_filevault.blk"));
        Catalog cat;
        CHECK(ScanDisk(src, cat, nullptr));
        CHECK(cat.unreadableVolumes == 1);
        bool fv = false;
        for (const auto& n : cat.notes)
            if (n.find("FileVault") != std::string::npos) fv = true;
        CHECK(fv);
        for (const auto& n : cat.notes) CHECK(n.find("formatiert") == std::string::npos);
    }
    // Dateinamen aus macOS (zerlegte Umlaute) werden zusammengesetzt
    CHECK(ComposeMacName("Mu\xCC\x88ller a\xCC\x88o\xCC\x88") == "M\xC3\xBCller \xC3\xA4\xC3\xB6");
}

int main(int argc, char** argv) {
    std::string dir = argc > 1 ? argv[1] : "tests/data";
    TestImage(dir, "exfat_mbr.blk", "exFAT");
    TestImage(dir, "ntfs_gpt.blk", "NTFS");
    TestImage(dir, "fat16.blk", "FAT16");
    TestImage(dir, "fat32.blk", "FAT32");
    TestCarve(dir);
    TestRegressions(dir);
    TestBitLocker(dir);
    TestMac(dir);

    // Kategorien
    CHECK(CategoryFromName("Urlaub.JPG") == CatImage);
    CHECK(CategoryFromName("film.mov") == CatVideo);
    CHECK(CategoryFromName("brief.docx") == CatDocument);
    CHECK(CategoryFromName("ohne_endung") == CatOther);
    // FileSource: Abbild wächst während des Lesens (Explorer-/Live-Modus)
    {
        const char* tmp = "test_fs_wachsend.tmp";
        std::FILE* f = std::fopen(tmp, "wb");
        std::fputs("AAAA", f);
        std::fflush(f);
        FileSource src;
        CHECK(src.open(tmp));
        src.setSize(8);
        std::fputs("BBBB", f);
        std::fflush(f);
        char buf[8] = {};
        CHECK(src.read(0, buf, 8) == 0 && std::memcmp(buf, "AAAABBBB", 8) == 0);
        std::fclose(f);
        std::remove(tmp);
    }
    // Dateikopf-Prüfung und Namen
    {
        const std::uint8_t jpg[] = {0xFF, 0xD8, 0xFF, 0xE0, 0, 0x10};
        const std::uint8_t zero[16] = {};
        const std::uint8_t mp4[] = {0, 0, 0, 0x18, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm'};
        CHECK(CheckHeader("a.JPG", jpg, sizeof jpg) == 1);
        CHECK(CheckHeader("a.png", jpg, sizeof jpg) == 0);
        CHECK(CheckHeader("a.jpg", zero, sizeof zero) == -2);
        CHECK(CheckHeader("film.MOV", mp4, sizeof mp4) == 1);
        CHECK(CheckHeader("x.unbekannt", jpg, sizeof jpg) == -1);
        CHECK(SafeFileName("a:b?.txt") == "a_b_.txt");
        CHECK(SafeFileName("CON.txt") == "_CON.txt");
        CHECK(SafeFileName("ende. ") == "ende");
    }
    // LZNT1: unkomprimierter Block
    {
        std::uint8_t in[2 + 5] = {0x04, 0x30, 'H', 'a', 'l', 'l', 'o'};
        std::uint8_t out[16] = {};
        CHECK(Lznt1Decompress(in, sizeof in, out, sizeof out) == 5 && std::memcmp(out, "Hallo", 5) == 0);
    }
    if (g_fail == 0) std::printf("Alle Dateisystem-Tests bestanden.\n");
    return g_fail ? 1 : 0;
}

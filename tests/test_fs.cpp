// Tests der Dateisystem-Leser mit echten (kleinen) Datenträger-Abbildern aus tests/data.
// Jede Testdatei enthält ein Prüfmuster: Byte i = (fnv1a(dateiname) + i*131) & 255.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>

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

int main(int argc, char** argv) {
    std::string dir = argc > 1 ? argv[1] : "tests/data";
    TestImage(dir, "exfat_mbr.blk", "exFAT");
    TestImage(dir, "ntfs_gpt.blk", "NTFS");
    TestImage(dir, "fat16.blk", "FAT16");
    TestImage(dir, "fat32.blk", "FAT32");
    TestCarve(dir);
    TestRegressions(dir);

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

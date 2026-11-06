// Prüfwerkzeug: Abbild einlesen, auflisten, Dateien wiederherstellen.
//   fs_tool <abbild> list
//   fs_tool <abbild> extract <zielordner> [--deleted]
//   fs_tool <abbild> carve | carve-extract <zielordner>   (Tiefensuche)
//   fs_tool <abbild> ... [--map <abbild.rettung-map>]
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "../src/fs/catalog.h"

using namespace fsr;

static void MakeDirs(const std::string& p) {
    std::string cur;
    for (std::size_t i = 0; i < p.size(); ++i) {
        cur += p[i];
        if (p[i] == '/') mkdir(cur.c_str(), 0755);
    }
    mkdir(p.c_str(), 0755);
}

static std::string Flags(const Node& n) {
    std::string f;
    if (n.flags & NodeDeleted) f += " [gelöscht]";
    if (n.flags & NodeGuessed) f += " [geschätzt]";
    if (n.flags & NodeOverwritten) f += " [überschrieben]";
    if (n.flags & NodeTruncated) f += " [unvollständig]";
    if (n.flags & NodeCompressed) f += " [komprimiert]";
    if (n.flags & NodeOrphan) f += " [verwaist]";
    if (n.flags & NodeMetaDamaged) f += " [verwaltung-defekt]";
    return f;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Aufruf: fs_tool <abbild> list|extract <ziel> [--deleted] [--map datei]\n");
        return 2;
    }
    FileSource src;
    if (!src.open(argv[1])) {
        std::perror("open");
        return 1;
    }
    rescue::RangeMap missing;
    bool withDeleted = false;
    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "--deleted") == 0) withDeleted = true;
        if (std::strcmp(argv[i], "--map") == 0 && i + 1 < argc) {
            std::ifstream in(argv[++i]);
            std::stringstream ss;
            ss << in.rdbuf();
            rescue::i64 size = 0;
            if (rescue::RangeMap::parse(ss.str(), size, missing)) {
                src.setMissing(&missing);
                src.setSize(size);
            }
        }
    }
    Catalog cat;
    ScanDisk(src, cat, nullptr);
    for (auto& n : cat.notes) std::printf("# %s\n", n.c_str());

    std::string mode = argv[2];
    if (mode == "carve-extract" && argc >= 4) {
        // Tiefensuche und alle Funde (auch aus dem Dateisystem) in einen Ordner schreiben
        CarveDisk(src, nullptr, cat, nullptr);
        std::string out = argv[3];
        MakeDirs(out);
        int k = 0;
        for (const Node& n : cat.nodes) {
            if (n.isDir() || (n.flags & NodeDetached)) continue;
            std::string full = out + "/" + std::to_string(k++) + "_" + n.name;
            std::FILE* f = std::fopen(full.c_str(), "wb");
            if (!f) continue;
            ExtractNode(src, n, [&](i64 off, const void* d, std::size_t len) {
                fseeko(f, off, SEEK_SET);
                return std::fwrite(d, 1, len, f) == len;
            });
            std::fclose(f);
        }
        return 0;
    }
    if (mode == "carve") {
        CarveDisk(src, missing.empty() ? nullptr : &missing, cat, nullptr);
        std::size_t n = 0;
        for (std::size_t i = 0; i < cat.nodes.size(); ++i)
            if (!cat.nodes[i].isDir() && cat.path(static_cast<std::int32_t>(i)).rfind("Tiefensuche", 0) == 0) {
                ++n;
                if (n <= 40) std::printf("%s\t%lld\n", cat.path(static_cast<std::int32_t>(i)).c_str(), (long long)cat.nodes[i].size);
            }
        std::printf("# Tiefensuche: %zu Funde\n", n);
        return 0;
    }
    if (mode == "list") {
        for (std::size_t i = 0; i < cat.nodes.size(); ++i) {
            const Node& n = cat.nodes[i];
            if (n.flags & NodeDetached) continue;
            std::printf("%s%s\t%lld\t%s%s\n", n.isDir() ? "D " : "F ", cat.path(static_cast<std::int32_t>(i)).c_str(),
                        static_cast<long long>(n.size), CategoryName(n.category), Flags(n).c_str());
        }
        std::printf("# Dateien: %zu\n", cat.fileCount());
        return 0;
    }
    if (mode == "extract" && argc >= 4) {
        std::string out = argv[3];
        int files = 0;
        long long badTotal = 0;
        for (std::size_t i = 0; i < cat.nodes.size(); ++i) {
            const Node& n = cat.nodes[i];
            if (n.isDir() || (n.flags & NodeDetached)) continue;
            if ((n.flags & NodeDeleted) && !withDeleted) continue;
            // gelöschte Dateien unter ihrem Pfad + Kennzeichen ablegen
            bool underDeleted = false;
            for (std::int32_t p = n.parent; p >= 0; p = cat.nodes[static_cast<std::size_t>(p)].parent)
                if (cat.nodes[static_cast<std::size_t>(p)].flags & NodeDeleted) underDeleted = true;
            if (underDeleted && !withDeleted) continue;
            std::string path = cat.path(static_cast<std::int32_t>(i));
            for (auto& c : path)
                if (c == '\\') c = '/';
            if (n.flags & NodeDeleted) path = "_GELOESCHT/" + path;
            std::string full = out + "/" + path;
            MakeDirs(full.substr(0, full.find_last_of('/')));
            std::FILE* f = std::fopen(full.c_str(), "wb");
            if (!f) continue;
            i64 bad = ExtractNode(src, n, [&](i64 off, const void* d, std::size_t len) {
                fseeko(f, off, SEEK_SET);
                return std::fwrite(d, 1, len, f) == len;
            });
            if (ftruncate(fileno(f), n.size) != 0) {}
            std::fclose(f);
            ++files;
            if (bad) {
                badTotal += bad;
                std::printf("BESCHAEDIGT %s (%lld Byte)\n", path.c_str(), static_cast<long long>(bad));
            }
        }
        std::printf("# extrahiert: %d Dateien, unlesbar: %lld Byte\n", files, badTotal);
        return 0;
    }
    return 2;
}

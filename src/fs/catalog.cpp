#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <mutex>

#include "bitlocker.h"
#include "fs_internal.h"

namespace fsr {

// ================================================================ Quellen

i64 SubSource::read(i64 off, void* buf, std::size_t len) {
    if (off < 0 || off >= len_) {
        std::memset(buf, 0, len);
        return static_cast<i64>(len);
    }
    std::size_t inside = static_cast<std::size_t>(std::min<i64>(static_cast<i64>(len), len_ - off));
    i64 bad = base_.read(off_ + off, buf, inside);
    if (inside < len) {
        std::memset(static_cast<std::uint8_t*>(buf) + inside, 0, len - inside);
        bad += static_cast<i64>(len - inside);
    }
    return bad;
}

FileSource::~FileSource() {
    if (f_) std::fclose(f_);
}

static bool Seek(std::FILE* f, i64 off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET) == 0;
#else
    return fseeko(f, static_cast<off_t>(off), SEEK_SET) == 0;
#endif
}

static i64 Tell(std::FILE* f) {
#ifdef _WIN32
    return _ftelli64(f);
#else
    return static_cast<i64>(ftello(f));
#endif
}

bool FileSource::open(const std::string& path) {
    f_ = std::fopen(path.c_str(), "rb");
    if (!f_) return false;
    std::fseek(f_, 0, SEEK_END);
    fileSize_ = size_ = Tell(f_);
    return true;
}

#ifdef _WIN32
bool FileSource::open(const std::wstring& path) {
    f_ = _wfsopen(path.c_str(), L"rb", 0x40 /* _SH_DENYNO */);
    if (!f_) return false;
    _fseeki64(f_, 0, SEEK_END);
    fileSize_ = size_ = Tell(f_);
    return true;
}
#endif

i64 FileSource::read(i64 off, void* buf, std::size_t len) {
    auto* b = static_cast<std::uint8_t*>(buf);
    std::memset(b, 0, len);
    i64 bad = 0;
    i64 end = off + static_cast<i64>(len);
    if (end > fileSize_ && f_) {
        // Das Abbild kann während des Lesens wachsen (laufende Sicherung) -> Größe neu bestimmen
        std::fseek(f_, 0, SEEK_END);
        fileSize_ = Tell(f_);
    }
    // Teile hinter dem Dateiende (Abbild noch nicht fertig) gelten als fehlend
    i64 readable = std::max<i64>(0, std::min(end, fileSize_) - off);
    if (off >= 0 && readable > 0 && f_ && Seek(f_, off)) {
        std::size_t got = std::fread(b, 1, static_cast<std::size_t>(readable), f_);
        readable = static_cast<i64>(got);
    } else {
        readable = 0;
    }
    bad += static_cast<i64>(len) - readable;
    if (missing_) {
        missing_->forEachIn(off, off + readable, [&](i64 s, i64 e) {
            std::memset(b + (s - off), 0, static_cast<std::size_t>(e - s));
            bad += e - s;
        });
    }
    return bad;
}

// ================================================================ Kategorien

const char* CategoryName(Category c) {
    switch (c) {
    case CatImage: return "Bilder";
    case CatVideo: return "Videos";
    case CatAudio: return "Musik";
    case CatDocument: return "Dokumente";
    case CatMail: return "E-Mails & Kontakte";
    case CatArchive: return "Archive";
    default: return "Sonstige";
    }
}

Category CategoryFromName(const std::string& name) {
    static const std::map<std::string, Category> ext = {
        {"jpg", CatImage}, {"jpeg", CatImage}, {"jpe", CatImage}, {"png", CatImage}, {"gif", CatImage},
        {"bmp", CatImage}, {"tif", CatImage}, {"tiff", CatImage}, {"heic", CatImage}, {"heif", CatImage},
        {"webp", CatImage}, {"raw", CatImage}, {"cr2", CatImage}, {"cr3", CatImage}, {"nef", CatImage},
        {"arw", CatImage}, {"dng", CatImage}, {"orf", CatImage}, {"rw2", CatImage}, {"raf", CatImage},
        {"psd", CatImage}, {"svg", CatImage}, {"ico", CatImage}, {"jfif", CatImage}, {"srw", CatImage},
        {"mp4", CatVideo}, {"mov", CatVideo}, {"avi", CatVideo}, {"mkv", CatVideo}, {"wmv", CatVideo},
        {"m4v", CatVideo}, {"mpg", CatVideo}, {"mpeg", CatVideo}, {"3gp", CatVideo}, {"mts", CatVideo},
        {"m2ts", CatVideo}, {"webm", CatVideo}, {"flv", CatVideo}, {"vob", CatVideo}, {"insv", CatVideo},
        {"lrv", CatVideo},
        {"mp3", CatAudio}, {"wav", CatAudio}, {"flac", CatAudio}, {"m4a", CatAudio}, {"aac", CatAudio},
        {"ogg", CatAudio}, {"wma", CatAudio}, {"aiff", CatAudio}, {"aif", CatAudio}, {"opus", CatAudio},
        {"mid", CatAudio}, {"amr", CatAudio},
        {"pdf", CatDocument}, {"doc", CatDocument}, {"docx", CatDocument}, {"docm", CatDocument},
        {"xls", CatDocument}, {"xlsx", CatDocument}, {"xlsm", CatDocument}, {"ppt", CatDocument},
        {"pptx", CatDocument}, {"odt", CatDocument}, {"ods", CatDocument}, {"odp", CatDocument},
        {"rtf", CatDocument}, {"txt", CatDocument}, {"csv", CatDocument}, {"md", CatDocument},
        {"pages", CatDocument}, {"numbers", CatDocument}, {"key", CatDocument}, {"xps", CatDocument},
        {"epub", CatDocument}, {"one", CatDocument}, {"pub", CatDocument}, {"vsd", CatDocument},
        {"vsdx", CatDocument}, {"dwg", CatDocument}, {"dxf", CatDocument}, {"mdb", CatDocument},
        {"accdb", CatDocument}, {"html", CatDocument}, {"htm", CatDocument}, {"xml", CatDocument},
        {"json", CatDocument}, {"kdbx", CatDocument},
        {"pst", CatMail}, {"ost", CatMail}, {"eml", CatMail}, {"msg", CatMail}, {"mbox", CatMail},
        {"vcf", CatMail}, {"ics", CatMail}, {"msf", CatMail}, {"dbx", CatMail},
        {"zip", CatArchive}, {"rar", CatArchive}, {"7z", CatArchive}, {"tar", CatArchive}, {"gz", CatArchive},
        {"bz2", CatArchive}, {"xz", CatArchive}, {"iso", CatArchive}, {"cab", CatArchive}, {"tgz", CatArchive},
    };
    std::size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= name.size()) return CatOther;
    std::string e = name.substr(dot + 1);
    for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto it = ext.find(e);
    return it == ext.end() ? CatOther : it->second;
}

// ================================================================ Katalog

std::int32_t Catalog::add(Node n) {
    std::int32_t idx = static_cast<std::int32_t>(nodes.size());
    std::int32_t parent = n.parent;
    nodes.push_back(std::move(n));
    if (parent >= 0) nodes[static_cast<std::size_t>(parent)].children.push_back(idx);
    else roots.push_back(idx);
    return idx;
}

std::string Catalog::path(std::int32_t idx) const {
    std::vector<const std::string*> parts;
    for (int guard = 0; idx >= 0 && guard < 4096; ++guard) {
        parts.push_back(&nodes[static_cast<std::size_t>(idx)].name);
        idx = nodes[static_cast<std::size_t>(idx)].parent;
    }
    std::string p;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!p.empty()) p += '\\';
        p += **it;
    }
    return p;
}

void Catalog::finish() {
    for (auto& n : nodes)
        if (!n.isDir()) n.category = CategoryFromName(n.name);
    auto lower = [](const std::string& s) {
        std::string r = s;
        for (auto& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return r;
    };
    for (auto& n : nodes) {
        std::sort(n.children.begin(), n.children.end(), [&](std::int32_t a, std::int32_t b) {
            const Node& x = nodes[static_cast<std::size_t>(a)];
            const Node& y = nodes[static_cast<std::size_t>(b)];
            if (x.isDir() != y.isDir()) return x.isDir();
            bool xv = (x.flags & NodeVirtual) != 0, yv = (y.flags & NodeVirtual) != 0;
            if (xv != yv) return yv;  // virtuelle Ordner ans Ende
            return lower(x.name) < lower(y.name);
        });
    }
}

std::size_t Catalog::fileCount() const {
    std::size_t c = 0;
    for (const auto& n : nodes)
        if (!n.isDir() && !(n.flags & NodeDetached)) ++c;
    return c;
}

// ================================================================ Lesen von Dateien

i64 ExtractNode(Source& raw, const Node& n, const std::function<bool(i64, const void*, std::size_t)>& write) {
    if (n.isDir()) return 0;
    // Dateien in entsperrten BitLocker-Laufwerken beim Lesen entschlüsseln
    DecryptView view(raw);
    Source& disk = view.source();
    if (!n.resident.empty() || (n.extents.empty() && n.size <= 0)) {
        std::size_t len = static_cast<std::size_t>(std::min<i64>(n.size, static_cast<i64>(n.resident.size())));
        if (len > 0 && !write(0, n.resident.data(), len)) return -1;
        return 0;
    }
    i64 bad = 0;
    if ((n.flags & NodeCompressed) && n.compUnit > 0 && n.compUnit <= (1u << 24)) {
        // NTFS-Kompression: jede Einheit ist entweder leer, unkomprimiert oder LZNT1
        const i64 cu = n.compUnit;
        std::vector<std::uint8_t> comp(static_cast<std::size_t>(cu)), out(static_cast<std::size_t>(cu));
        for (i64 u = 0; u < n.size; u += cu) {
            i64 alloc = 0, unitBad = 0;
            for (const Extent& e : n.extents) {
                i64 s = std::max(u, e.fileOffset), t = std::min(u + cu, e.fileOffset + e.length);
                if (t <= s || e.diskOffset < 0) continue;
                unitBad += disk.read(e.diskOffset + (s - e.fileOffset), comp.data() + (s - u), static_cast<std::size_t>(t - s));
                alloc += t - s;
            }
            std::size_t want = static_cast<std::size_t>(std::min(cu, n.size - u));
            if (alloc == 0) {
                std::memset(out.data(), 0, want);
            } else if (alloc >= cu) {
                std::memcpy(out.data(), comp.data(), want);
                bad += unitBad;
            } else {
                std::memset(out.data(), 0, out.size());
                std::size_t got = Lznt1Decompress(comp.data(), static_cast<std::size_t>(alloc), out.data(), out.size());
                if (unitBad || got < want) bad += static_cast<i64>(want);  // kaputte Einheit: ganz als unsicher zählen
            }
            if (!write(u, out.data(), want)) return -1;
        }
        return bad;
    }
    std::vector<std::uint8_t> buf(1 << 20);
    i64 covered = 0;
    for (const Extent& e : n.extents) {
        if (e.fileOffset >= n.size) break;
        i64 len = std::min(e.length, n.size - e.fileOffset);
        for (i64 done = 0; done < len;) {
            std::size_t chunk = static_cast<std::size_t>(std::min<i64>(static_cast<i64>(buf.size()), len - done));
            if (e.diskOffset < 0) std::memset(buf.data(), 0, chunk);
            else bad += disk.read(e.diskOffset + done, buf.data(), chunk);
            if (!write(e.fileOffset + done, buf.data(), chunk)) return -1;
            done += static_cast<i64>(chunk);
        }
        covered = std::max(covered, e.fileOffset + len);
    }
    if (covered < n.size) bad += n.size - covered;  // Teile ohne bekannte Lage
    return bad;
}

void AppendReadRanges(const Node& n, std::vector<std::pair<i64, i64>>& out) {
    const i64 g = 4096;
    for (const Extent& e : n.extents)
        if (e.diskOffset >= 0 && e.fileOffset < n.size) {
            i64 a = e.diskOffset, z = e.diskOffset + std::min(e.length, n.size - e.fileOffset);
            out.emplace_back(a / g * g, (z + g - 1) / g * g);
        }
}

i64 BytesInRanges(const Node& n, const rescue::RangeMap& ranges) {
    i64 total = 0;
    for (const Extent& e : n.extents) {
        if (e.diskOffset < 0 || e.fileOffset >= n.size) continue;
        i64 len = std::min(e.length, n.size - e.fileOffset);
        total += ranges.bytesIn(e.diskOffset, e.diskOffset + len);
    }
    return total;
}

void AddExtent(std::vector<Extent>& ex, i64 fileOff, i64 diskOff, i64 len) {
    if (len <= 0) return;
    if (!ex.empty()) {
        Extent& last = ex.back();
        bool contiguousFile = last.fileOffset + last.length == fileOff;
        bool contiguousDisk = (last.diskOffset < 0 && diskOff < 0) ||
                              (last.diskOffset >= 0 && diskOff >= 0 && last.diskOffset + last.length == diskOff);
        if (contiguousFile && contiguousDisk) {
            last.length += len;
            return;
        }
    }
    ex.push_back(Extent{fileOff, diskOff, len});
}

// ================================================================ Prüfungen

int CheckHeader(const std::string& name, const std::uint8_t* p, std::size_t n) {
    if (n == 0) return -1;
    bool allZero = true;
    for (std::size_t i = 0; i < std::min<std::size_t>(n, 512); ++i)
        if (p[i]) allZero = false;
    std::size_t dot = name.find_last_of('.');
    std::string e = dot == std::string::npos ? "" : name.substr(dot + 1);
    for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto has = [&](std::size_t off, const char* sig, std::size_t len) {
        return n >= off + len && std::memcmp(p + off, sig, len) == 0;
    };
    auto any = [&](std::initializer_list<const char*> l) {
        for (const char* x : l)
            if (e == x) return true;
        return false;
    };
    int r = -1;
    if (any({"jpg", "jpeg", "jpe", "jfif"})) r = has(0, "\xFF\xD8\xFF", 3);
    else if (e == "png") r = has(0, "\x89PNG", 4);
    else if (e == "gif") r = has(0, "GIF8", 4);
    else if (e == "bmp") r = has(0, "BM", 2);
    else if (any({"tif", "tiff", "cr2", "nef", "arw", "dng", "orf", "srw"})) r = has(0, "II*\0", 4) || has(0, "MM\0*", 4);
    else if (e == "rw2") r = has(0, "IIU\0", 4);
    else if (e == "raf") r = has(0, "FUJIFILM", 8);
    else if (e == "psd") r = has(0, "8BPS", 4);
    else if (e == "webp" || e == "avi" || e == "wav") r = has(0, "RIFF", 4);
    else if (any({"mp4", "mov", "m4v", "m4a", "3gp", "heic", "heif", "cr3", "insv", "lrv"}))
        r = has(4, "ftyp", 4) || has(4, "moov", 4) || has(4, "mdat", 4) || has(4, "wide", 4) || has(4, "free", 4) ||
            has(4, "skip", 4) || has(4, "pnot", 4);
    else if (any({"mkv", "webm"})) r = has(0, "\x1A\x45\xDF\xA3", 4);
    else if (any({"mpg", "mpeg", "vob"})) r = has(0, "\0\0\x01", 3);
    else if (e == "mts" || e == "m2ts") r = n > 4 && (p[4] == 0x47 || p[0] == 0x47);
    else if (e == "flv") r = has(0, "FLV", 3);
    else if (e == "wmv" || e == "wma") r = has(0, "\x30\x26\xB2\x75", 4);
    else if (e == "mp3") r = has(0, "ID3", 3) || (n > 1 && p[0] == 0xFF && (p[1] & 0xE0) == 0xE0);
    else if (e == "flac") r = has(0, "fLaC", 4);
    else if (e == "ogg" || e == "opus") r = has(0, "OggS", 4);
    else if (e == "pdf") r = has(0, "%PDF", 4);
    else if (any({"docx", "xlsx", "pptx", "docm", "xlsm", "odt", "ods", "odp", "epub", "zip", "pages", "numbers", "key",
                  "vsdx", "xps"}))
        r = has(0, "PK\x03\x04", 4) || has(0, "PK\x05\x06", 4);
    else if (any({"doc", "xls", "ppt", "msg", "pub", "vsd", "one"})) r = has(0, "\xD0\xCF\x11\xE0", 4) || (e == "one" && n > 0);
    else if (e == "rtf") r = has(0, "{\\rtf", 5);
    else if (e == "pst" || e == "ost") r = has(0, "!BDN", 4);
    else if (e == "rar") r = has(0, "Rar!", 4);
    else if (e == "7z") r = has(0, "7z\xBC\xAF", 4);
    else if (e == "gz" || e == "tgz") r = has(0, "\x1F\x8B", 2);
    else if (e == "kdbx") r = has(0, "\x03\xD9\xA2\x9A", 4);
    if (allZero) return -2;
    return r;
}

std::string SafeFileName(const std::string& in) {
    std::string s;
    for (unsigned char c : in) {
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' ||
            c == '*')
            s += '_';
        else
            s += static_cast<char>(c);
    }
    while (!s.empty() && (s.back() == '.' || s.back() == ' ')) s.pop_back();
    if (s.empty()) s = "_";
    std::string base = s.substr(0, s.find('.'));
    for (auto& c : base) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    static const char* reserved[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7",
                                     "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    for (const char* r : reserved)
        if (base == r) return "_" + s;
    return s;
}

// ================================================================ Hilfen

std::size_t Lznt1Decompress(const std::uint8_t* in, std::size_t inLen, std::uint8_t* out, std::size_t outLen) {
    std::size_t ip = 0, op = 0;
    while (ip + 2 <= inLen && op < outLen) {
        std::uint16_t h = U16(in + ip);
        ip += 2;
        if (h == 0) break;
        std::size_t chunkLen = (h & 0x0FFF) + 1u;
        std::size_t chunkEnd = std::min(inLen, ip + chunkLen);
        std::size_t chunkStart = op;
        if (!(h & 0x8000)) {  // unkomprimierter Block
            std::size_t n = std::min(chunkEnd - ip, outLen - op);
            std::memcpy(out + op, in + ip, n);
            op += n;
            ip = chunkEnd;
            continue;
        }
        while (ip < chunkEnd && op < outLen) {
            std::uint8_t flags = in[ip++];
            for (int bit = 0; bit < 8 && ip < chunkEnd && op < outLen; ++bit) {
                if (!((flags >> bit) & 1)) {
                    out[op++] = in[ip++];
                    continue;
                }
                if (ip + 2 > chunkEnd) return op;
                std::uint16_t t = U16(in + ip);
                ip += 2;
                std::size_t pos = op - chunkStart;
                if (pos == 0) return op;
                int lenBits = 12;
                for (std::size_t i = pos - 1; i >= 0x10; i >>= 1) --lenBits;
                std::size_t disp = (t >> lenBits) + 1u;
                std::size_t len = (t & ((1u << lenBits) - 1)) + 3u;
                if (disp > pos) return op;
                for (std::size_t k = 0; k < len && op < outLen; ++k, ++op) out[op] = out[op - disp];
            }
        }
        ip = chunkEnd;
        // jeder Block steht für 4 KB; kürzere Blöcke werden mit Nullen aufgefüllt
        if (ip < inLen && op - chunkStart < 4096) {
            std::size_t pad = std::min<std::size_t>(4096 - (op - chunkStart), outLen - op);
            std::memset(out + op, 0, pad);
            op += pad;
        }
    }
    return op;
}

std::string Utf16ToUtf8(const std::uint16_t* s, std::size_t len) {
    std::string out;
    out.reserve(len);
    for (std::size_t i = 0; i < len; ++i) {
        std::uint32_t c = s[i];
        if (c == 0) break;
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < len && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = 0xFFFD;
        }
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}

static std::int64_t DaysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

std::int64_t DosTimeToFileTime(std::uint16_t date, std::uint16_t time, int extraMs) {
    if (date == 0) return 0;
    int year = 1980 + (date >> 9);
    unsigned month = (date >> 5) & 0x0F, day = date & 0x1F;
    if (month < 1 || month > 12 || day < 1) return 0;
    int hour = time >> 11, minute = (time >> 5) & 0x3F, sec = (time & 0x1F) * 2;
    std::int64_t days = DaysFromCivil(year, month, day);  // seit 1970
    std::int64_t secs = days * 86400 + hour * 3600 + minute * 60 + sec;
    const std::int64_t epochDiff = 11644473600LL;  // 1601 -> 1970
    return (secs + epochDiff) * 10000000LL + static_cast<std::int64_t>(extraMs) * 10000LL;
}

std::string FormatSize(i64 b) {
    char buf[64];
    double v = static_cast<double>(b);
    if (b < 1024) std::snprintf(buf, sizeof buf, "%lld Byte", static_cast<long long>(b));
    else if (v < 1024.0 * 1024) std::snprintf(buf, sizeof buf, "%.1f KB", v / 1024);
    else if (v < 1024.0 * 1024 * 1024) std::snprintf(buf, sizeof buf, "%.1f MB", v / (1024 * 1024));
    else if (v < 1024.0 * 1024 * 1024 * 1024) std::snprintf(buf, sizeof buf, "%.1f GB", v / (1024.0 * 1024 * 1024));
    else std::snprintf(buf, sizeof buf, "%.2f TB", v / (1024.0 * 1024 * 1024 * 1024));
    std::string s = buf;
    for (auto& c : s)
        if (c == '.') c = ',';
    return s;
}

// ================================================================ Partitionen

FsType DetectFs(const std::uint8_t* s, i64* volBytes) {
    if (IsBitLockerBootSector(s)) {  // vor FAT prüfen: BitLocker To Go sieht aus wie FAT
        if (volBytes) *volBytes = 0;  // Größe steht in den BitLocker-Verwaltungsdaten
        return FsType::BitLocker;
    }
    if (std::memcmp(s + 3, "NTFS    ", 8) == 0) {
        std::uint16_t bps = U16(s + 11);
        if (bps >= 256 && bps <= 4096) {
            if (volBytes) *volBytes = static_cast<i64>(U64(s + 40) + 1) * bps;
            return FsType::Ntfs;
        }
    }
    if (std::memcmp(s + 3, "EXFAT   ", 8) == 0) {
        int shift = s[108];
        if (shift >= 9 && shift <= 12) {
            if (volBytes) *volBytes = static_cast<i64>(U64(s + 72)) << shift;
            return FsType::ExFat;
        }
    }
    // FAT: plausibler BIOS-Parameterblock
    std::uint16_t bps = U16(s + 11);
    std::uint8_t spc = s[13];
    bool bpsOk = bps == 512 || bps == 1024 || bps == 2048 || bps == 4096;
    bool spcOk = spc != 0 && (spc & (spc - 1)) == 0;
    bool jumpOk = s[0] == 0xEB || s[0] == 0xE9;
    if (bpsOk && spcOk && jumpOk && U16(s + 14) >= 1 && s[16] >= 1 && s[16] <= 4 && s[510] == 0x55 && s[511] == 0xAA) {
        std::uint32_t tot = U16(s + 19) ? U16(s + 19) : U32(s + 32);
        std::uint32_t fatsz = U16(s + 22) ? U16(s + 22) : U32(s + 36);
        if (tot > 0 && fatsz > 0) {
            if (volBytes) *volBytes = static_cast<i64>(tot) * bps;
            return FsType::Fat;
        }
    }
    return FsType::Unknown;
}

namespace {

struct Found {
    i64 offset, length;
    FsType type;
    std::string desc;  // nur bei unbekanntem Dateisystem: Partitionsart laut Tabelle
};

// Erkennt das Dateisystem ab 'off' (liest 4 KB: APFS/HFS+ stehen nicht im ersten Sektor)
FsType DetectFsAt(Source& disk, i64 off, i64* volBytes) {
    std::uint8_t s[4096] = {};
    disk.read(off, s, sizeof s);
    FsType t = DetectFs(s, volBytes);
    if (t != FsType::Unknown) return t;
    if (U32(s + 32) == 0x4253584E) {  // "NXSB": APFS-Container
        std::uint32_t bs = U32(s + 36);
        if (volBytes) *volBytes = static_cast<i64>(U64(s + 40)) * bs;
        if (bs >= 4096 && bs <= 65536) return FsType::Apfs;
    }
    const std::uint8_t* vh = s + 1024;
    std::uint16_t sig = BE16(vh);
    if (sig == 0x482B || sig == 0x4858) {  // "H+" / "HX"
        std::uint32_t bs = BE32(vh + 40);
        if (bs >= 512 && (bs & (bs - 1)) == 0) {
            if (volBytes) *volBytes = static_cast<i64>(BE32(vh + 44)) * bs;
            return FsType::HfsPlus;
        }
    }
    if (sig == 0x4244 && BE16(vh + 0x7C) == 0x482B) {  // HFS-Hülle mit eingebettetem HFS+
        if (volBytes) *volBytes = static_cast<i64>(BE16(vh + 0x12)) * BE32(vh + 0x14);
        return FsType::HfsPlus;
    }
    return FsType::Unknown;
}

// Partitionsart laut GPT (für Partitionen, deren Dateisystem nicht lesbar ist)
std::string GptTypeName(const std::uint8_t* g) {
    char t[40];
    std::snprintf(t, sizeof t, "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", U32(g), U16(g + 4), U16(g + 6), g[8], g[9],
                  g[10], g[11], g[12], g[13], g[14], g[15]);
    std::string id = t;
    struct K {
        const char* id;
        const char* name;
    };
    static const K known[] = {
        {"7C3457EF-0000-11AA-AA11-00306543ECAC", "APFS (Mac)"},
        {"48465300-0000-11AA-AA11-00306543ECAC", "HFS+ (Mac)"},
        {"53746F72-6167-11AA-AA11-00306543ECAC", "Apple Core Storage (Mac, FileVault/Fusion Drive)"},
        {"426F6F74-0000-11AA-AA11-00306543ECAC", "Apple-Startpartition"},
        {"0FC63DAF-8483-4772-8E79-3D69D8477DE4", "Linux"},
        {"EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", "Windows-Daten"},
        {"DE94BBA4-06D1-4D40-A16A-BFD50179D6AC", "Windows-Wiederherstellung"},
        {"C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "EFI-System"},
    };
    for (const K& k : known)
        if (id == k.id) return k.name;
    return "Typ " + id;
}

const char* FsName(FsType t) {
    switch (t) {
    case FsType::Fat: return "FAT";
    case FsType::ExFat: return "exFAT";
    case FsType::Ntfs: return "NTFS";
    case FsType::BitLocker: return "BitLocker";
    case FsType::Apfs: return "APFS";
    case FsType::HfsPlus: return "HFS+";
    default: return "?";
    }
}

// Schlüssel für ein BitLocker-Volume: schon entsperrt (gleiche Kennung), angehalten (Klartext-
// Schlüssel) oder mit einer bereits eingegebenen Eingabe. Die Größe wird dabei an das
// entschlüsselte Dateisystem angepasst.
std::shared_ptr<const BitLockerKey> KeyFor(Source& disk, const BitLockerInfo& info, i64 offset, bool* clearKey,
                                           const ScanProgress& progress, std::size_t found) {
    for (const auto& k : BitLockerKeys()) {
        if (k->info.guid != info.guid) continue;
        if (k->info.volOffset == offset) {
            if (k->fitted) return k;
            // Größe noch nicht geprüft (Anfang des Laufwerks war beim Entsperren noch nicht gelesen)
            auto f = std::make_shared<BitLockerKey>(*k);
            FitBitLockerKey(disk, *f);
            AddBitLockerKey(f);
            return f;
        }
        // dasselbe Laufwerk an anderer Stelle (anderes Abbild, verschobene Partition)
        auto moved = std::make_shared<BitLockerKey>(*k);
        moved->info.volOffset = offset;
        moved->info.volumeSize = info.volumeSize;
        FitBitLockerKey(disk, *moved);
        AddBitLockerKey(moved);
        return moved;
    }
    static std::mutex failMu;
    static std::vector<std::string> failed;  // GUID + Eingabe, die nicht passte
    std::vector<std::string> tries = {""};
    for (auto& sec : BitLockerSecrets()) tries.push_back(sec);
    for (const auto& sec : tries) {
        std::string tag = info.guid + "\n" + sec;
        {
            std::lock_guard<std::mutex> lock(failMu);
            if (std::find(failed.begin(), failed.end(), tag) != failed.end()) continue;
        }
        if (sec.empty() && !info.hasProtector(0x0000)) continue;
        if (progress && !sec.empty()) progress("Prüfe BitLocker-Schlüssel ...", found);
        auto k = UnlockAndFit(disk, info, sec, nullptr);
        if (k) {
            AddBitLockerKey(k);
            if (clearKey && sec.empty()) *clearKey = true;
            return k;
        }
        std::lock_guard<std::mutex> lock(failMu);
        failed.push_back(tag);
    }
    return nullptr;
}

void ProbeVolume(Source& disk, i64 off, i64 tableLen, std::vector<Found>& out) {
    i64 len = 0;
    FsType t = DetectFsAt(disk, off, &len);
    if (t == FsType::Unknown) return;
    for (const auto& f : out)
        if (f.offset == off) return;
    if (t == FsType::BitLocker) {
        // Größe: laut Partitionstabelle, sonst laut BitLocker (bei halb verschlüsselten Laufwerken kleiner)
        BitLockerInfo info;
        if (tableLen > 0) len = tableLen;
        else if (ReadBitLockerInfo(disk, off, info, nullptr)) {
            // mit Schlüssel: echte Größe des entschlüsselten Dateisystems (BitLocker-Angabe kann
            // veraltet sein und würde sonst die folgende Partition verdecken)
            auto key = KeyFor(disk, info, off, nullptr, nullptr, 0);
            len = key ? key->info.volumeSize : info.volumeSize;
        }
        if (len <= 0) len = disk.size() - off;
    }
    if (len <= 0 || (tableLen > 0 && len > tableLen + 1024 * 1024)) len = tableLen > 0 ? tableLen : len;
    out.push_back(Found{off, len, t, std::string()});
}

void ScanMbr(Source& disk, i64 sectorSize, std::vector<Found>& out, bool& isGpt) {
    std::uint8_t mbr[512];
    disk.read(0, mbr, sizeof mbr);
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return;
    for (int i = 0; i < 4; ++i) {
        const std::uint8_t* e = mbr + 446 + 16 * i;
        std::uint8_t type = e[4];
        std::uint32_t start = U32(e + 8), count = U32(e + 12);
        if (type == 0 || start == 0) continue;
        if (type == 0xEE) {
            isGpt = true;
            continue;
        }
        if (type == 0x05 || type == 0x0F || type == 0x85) {
            // erweiterte Partition: Kette der EBRs folgen (alle vier Einträge auswerten)
            i64 extBase = static_cast<i64>(start) * sectorSize;
            i64 ebr = extBase;
            std::vector<i64> seenEbr;
            for (int guard = 0; guard < 128 && ebr > 0; ++guard) {
                if (std::find(seenEbr.begin(), seenEbr.end(), ebr) != seenEbr.end()) break;
                seenEbr.push_back(ebr);
                std::uint8_t b[512];
                disk.read(ebr, b, sizeof b);
                if (b[510] != 0x55 || b[511] != 0xAA) break;
                i64 next = 0;
                for (int k = 0; k < 4; ++k) {
                    const std::uint8_t* l = b + 446 + 16 * k;
                    std::uint8_t lt = l[4];
                    if (lt == 0 || U32(l + 8) == 0) continue;
                    if (lt == 0x05 || lt == 0x0F || lt == 0x85) {
                        if (!next) next = extBase + static_cast<i64>(U32(l + 8)) * sectorSize;
                    } else {
                        ProbeVolume(disk, ebr + static_cast<i64>(U32(l + 8)) * sectorSize, static_cast<i64>(U32(l + 12)) * sectorSize,
                                    out);
                    }
                }
                ebr = next;
            }
            continue;
        }
        std::size_t before = out.size();
        ProbeVolume(disk, static_cast<i64>(start) * sectorSize, static_cast<i64>(count) * sectorSize, out);
        // Laufwerke mit 4-KB-Sektoren (manche USB-Gehäuse): Tabelle zählt in 4096-Byte-Einheiten
        if (out.size() == before && sectorSize == 512)
            ProbeVolume(disk, static_cast<i64>(start) * 4096, static_cast<i64>(count) * 4096, out);
    }
}

void ScanGpt(Source& disk, i64 sectorSize, std::vector<Found>& out) {
    std::uint8_t h[512];
    disk.read(sectorSize, h, sizeof h);
    if (std::memcmp(h, "EFI PART", 8) != 0) return;
    i64 entriesLba = static_cast<i64>(U64(h + 72));
    std::uint32_t count = std::min<std::uint32_t>(U32(h + 80), 1024);
    std::uint32_t esize = U32(h + 84);
    if (esize < 128 || esize > 4096) return;
    std::vector<std::uint8_t> ents(static_cast<std::size_t>(count) * esize);
    disk.read(entriesLba * sectorSize, ents.data(), ents.size());
    static const std::uint8_t zero[16] = {};
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* e = ents.data() + static_cast<std::size_t>(i) * esize;
        if (std::memcmp(e, zero, 16) == 0) continue;
        i64 first = static_cast<i64>(U64(e + 32)), last = static_cast<i64>(U64(e + 40));
        if (last < first) continue;
        std::size_t before = out.size();
        ProbeVolume(disk, first * sectorSize, (last - first + 1) * sectorSize, out);
        static const std::uint8_t msr[16] = {0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D,
                                             0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE};
        i64 len = (last - first + 1) * sectorSize;
        bool dup = false;
        for (const auto& f : out)
            if (f.offset == first * sectorSize) dup = true;
        // Dateisystem unbekannt/unlesbar: trotzdem anzeigen (wird mitgesichert, Tiefensuche möglich)
        if (out.size() == before && !dup && std::memcmp(e, msr, 16) != 0 && len >= 1024 * 1024)
            out.push_back(Found{first * sectorSize, len, FsType::Unknown, GptTypeName(e)});
    }
}

// Alte Apple-Partitionstabelle (Apple Partition Map, Macs bis ca. 2006)
void ScanApm(Source& disk, std::vector<Found>& out) {
    std::uint8_t b[512];
    disk.read(0, b, sizeof b);
    if (BE16(b) != 0x4552) return;  // "ER"
    std::uint32_t bs = BE16(b + 2);
    if (bs != 512 && bs != 1024 && bs != 2048 && bs != 4096) bs = 512;
    std::uint32_t count = 1;
    for (std::uint32_t i = 1; i <= count && i < 256; ++i) {
        disk.read(static_cast<i64>(i) * bs, b, sizeof b);
        if (BE16(b) != 0x504D) break;  // "PM"
        count = BE32(b + 4);
        i64 start = static_cast<i64>(BE32(b + 8)) * bs, len = static_cast<i64>(BE32(b + 12)) * bs;
        std::string type(reinterpret_cast<const char*>(b + 48), 32);
        type = type.substr(0, type.find('\0'));
        if (type == "Apple_partition_map" || type == "Apple_Free" || type.rfind("Apple_Driver", 0) == 0 ||
            type == "Apple_Patches" || len <= 0)
            continue;
        std::size_t before = out.size();
        ProbeVolume(disk, start, len, out);
        if (out.size() == before && len >= 1024 * 1024) out.push_back(Found{start, len, FsType::Unknown, type});
    }
}

}  // namespace

// Gefundenes BitLocker-Volume: mit bekanntem Schlüssel entschlüsselt einlesen, sonst als
// gesperrt anzeigen (das Abbild bleibt in jedem Fall verschlüsselt).
bool ScanBitLocker(Source& disk, i64 offset, i64 len, int nr, Catalog& cat, const ScanProgress& progress) {
    BitLockerInfo info;
    std::string why;
    Node root;
    root.flags = NodeDir | NodeVolume;
    const std::string label = "Partition " + std::to_string(nr) + " (BitLocker";
    if (!ReadBitLockerInfo(disk, offset, info, &why)) {
        root.name = label + ", " + FormatSize(len) + ") – Verwaltungsdaten beschädigt";
        root.flags |= NodeLocked;
        cat.add(root);
        cat.notes.push_back("BitLocker-Laufwerk bei " + FormatSize(offset) + " gefunden, aber nicht lesbar: " + why + ".");
        return true;
    }
    if (info.volumeSize <= 0) info.volumeSize = len;
    bool clearKey = false;
    std::shared_ptr<const BitLockerKey> key = KeyFor(disk, info, offset, &clearKey, progress, cat.fileCount());
    if (clearKey) cat.notes.push_back("BitLocker ist auf diesem Laufwerk angehalten – entsperrt ohne Schlüssel.");
    if (!key) {
        root.name = label + ", " + FormatSize(info.volumeSize) + ") – gesperrt";
        root.flags |= NodeLocked;
        std::int32_t r = cat.add(root);
        LockedVolume lv;
        lv.root = r;
        lv.offset = offset;
        lv.size = info.volumeSize;
        lv.guid = info.guid;
        lv.description = info.description;
        lv.method = info.methodName();
        lv.recoveryKeyIds = info.recoveryKeyIds();
        lv.recoveryKey = info.hasProtector(0x0800);
        lv.password = info.hasProtector(0x2000);
        lv.tpm = info.hasProtector(0x0100) || info.hasProtector(0x0500) || info.hasProtector(0x0200);
        cat.locked.push_back(lv);
        std::string n = "BitLocker-verschlüsseltes Laufwerk gefunden (" + FormatSize(info.volumeSize) + ", " +
                        info.methodName();
        if (!info.description.empty()) n += ", „" + info.description + "“";
        n += "). Zum Öffnen wird der Wiederherstellungsschlüssel (48 Ziffern) oder das Kennwort gebraucht. "
             "Jedes BitLocker-Laufwerk hat einen eigenen Schlüssel. Nach dem Entsperren wird dahinter nach weiteren "
             "Partitionen gesucht (die Größenangabe von BitLocker kann nach einem Verkleinern veraltet sein).";
        cat.notes.push_back(n);
        for (const auto& id : lv.recoveryKeyIds)
            cat.notes.push_back("BitLocker-Wiederherstellungsschlüssel-ID: " + id + " (Schlüssel mit dieser ID im "
                                "Microsoft-Konto unter aka.ms/myrecoverykey suchen; die ersten 8 Zeichen genügen)");
        cat.notes.push_back("BitLocker-Laufwerkskennung: " + info.guid);
        return true;
    }
    DecryptSource dec(disk);
    std::uint8_t s[512];
    dec.read(offset, s, sizeof s);
    i64 innerLen = 0;
    FsType inner = DetectFs(s, &innerLen);
    i64 volLen = std::min(len, std::max<i64>(0, disk.size() - offset));
    if (volLen <= 0) volLen = len;
    root.name = "Partition " + std::to_string(nr) + " (" +
                (inner == FsType::Unknown || inner == FsType::BitLocker ? std::string("?") : std::string(FsName(inner))) +
                ", " + FormatSize(key->info.volumeSize) + ", BitLocker entsperrt)";
    std::int32_t r = cat.add(root);
    switch (inner) {
    case FsType::Fat: return ScanFat(dec, offset, volLen, cat, r, progress);
    case FsType::ExFat: return ScanExFat(dec, offset, volLen, cat, r, progress);
    case FsType::Ntfs: return ScanNtfs(dec, offset, volLen, cat, r, progress);
    default:
        cat.notes.push_back("BitLocker entsperrt, aber das Dateisystem darin ist nicht erkennbar (Anfang beschädigt?). "
                            "Die Tiefensuche durchsucht den entschlüsselten Inhalt.");
        return true;
    }
}

bool ScanDisk(Source& disk, Catalog& cat, const ScanProgress& progress) {
    if (progress && !progress("Suche Partitionen ...", 0)) return false;
    std::vector<Found> found;
    i64 len0 = 0;
    if (DetectFsAt(disk, 0, &len0) != FsType::Unknown) {
        ProbeVolume(disk, 0, disk.size(), found);  // Datenträger ohne Partitionstabelle
    } else {
        bool gpt = false;
        ScanMbr(disk, 512, found, gpt);
        if (gpt) {
            ScanGpt(disk, 512, found);
            if (found.empty()) ScanGpt(disk, 4096, found);
        }
        if (found.empty()) ScanApm(disk, found);
    }
    if (found.empty()) {
        // Partitionstabelle defekt: an üblichen Startpositionen nach Bootsektoren suchen
        // (z.B. nach "clean" in diskpart oder einer versehentlichen Neu-Initialisierung)
        cat.notes.push_back("Keine gültige Partitionstabelle – suche Dateisysteme an üblichen Positionen.");
        const i64 mb = 1024 * 1024;
        std::vector<i64> offsets = {63 * 512, 128 * 512, 2048 * 512, 34 * 512};
        for (i64 m = 2; m <= 256; ++m) offsets.push_back(m * mb);
        for (i64 o : offsets)
            if (o < disk.size()) ProbeVolume(disk, o, 0, found);
        // weitere Partitionen direkt hinter den gefundenen
        for (std::size_t i = 0; i < found.size() && i < 64; ++i) {
            if (progress && !progress("Suche weitere Partitionen ...", 0)) return false;
            const i64 end = found[i].offset + found[i].length;
            if (found[i].length <= 0 || end >= disk.size()) continue;
            std::vector<i64> next = {end};
            const i64 a = (end + mb - 1) / mb * mb;
            for (i64 k = 0; k <= 256; ++k) next.push_back(a + k * mb);
            std::size_t before = found.size();
            for (i64 o : next) {
                if (o >= disk.size()) break;
                ProbeVolume(disk, o, 0, found);
                if (found.size() > before) break;  // Nachfolger gefunden – von dort weitersuchen
            }
        }
        if (!found.empty())
            cat.notes.push_back("Partitionen ohne Partitionstabelle gefunden: " + std::to_string(found.size()) +
                                ". Die Dateien lassen sich trotzdem öffnen und kopieren.");
    }
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.offset < b.offset; });

    int nr = 0;
    for (const auto& f : found) {
        ++nr;
        if (f.type == FsType::BitLocker) {
            if (!ScanBitLocker(disk, f.offset, f.length, nr, cat, progress)) return false;
            continue;
        }
        Node root;
        root.name = "Partition " + std::to_string(nr) + " (" + FsName(f.type) + ", " + FormatSize(f.length) + ")";
        if (f.type == FsType::Unknown) {
            root.name = "Partition " + std::to_string(nr) + " (" + f.desc + ", " + FormatSize(f.length) +
                        ") – Dateisystem nicht lesbar";
            cat.notes.push_back("Partition " + std::to_string(nr) + " (" + f.desc + ", " + FormatSize(f.length) +
                                "): Dateisystem wird nicht erkannt. Sie wird beim Sichern trotzdem vollständig mitkopiert; "
                                "die Tiefensuche findet Fotos, Videos und Dokumente darin.");
        }
        root.flags = NodeDir | NodeVolume;
        std::int32_t r = cat.add(root);
        bool ok = true;
        i64 len = std::min(f.length, std::max<i64>(0, disk.size() - f.offset));
        if (len <= 0) len = f.length;
        switch (f.type) {
        case FsType::Fat: ok = ScanFat(disk, f.offset, len, cat, r, progress); break;
        case FsType::ExFat: ok = ScanExFat(disk, f.offset, len, cat, r, progress); break;
        case FsType::Ntfs: ok = ScanNtfs(disk, f.offset, len, cat, r, progress); break;
        case FsType::Apfs: ok = ScanApfs(disk, f.offset, len, cat, r, progress); break;
        case FsType::HfsPlus: ok = ScanHfsPlus(disk, f.offset, len, cat, r, progress); break;
        default: break;
        }
        if (!ok) return false;
    }
    if (found.empty()) cat.notes.push_back("Kein bekanntes Dateisystem (FAT, exFAT, NTFS, BitLocker, APFS, HFS+) gefunden.");
    cat.finish();
    if (cat.fileCount() == 0) {
        // nichts gefunden: erklären, was auf dem Datenträger ist
        if (progress) progress("Analysiere den Datenträger ...", 0);
        bool knownFs = std::any_of(found.begin(), found.end(), [](const Found& f) { return f.type != FsType::Unknown; });
        if (knownFs && cat.locked.empty() && cat.unreadableVolumes == 0)
            cat.notes.push_back("Das Dateisystem ist vorhanden, aber leer – der Datenträger wurde vermutlich formatiert oder "
                                "alles gelöscht. Die Tiefensuche findet die alten Dateien oft trotzdem.");
        if (cat.locked.empty() && cat.unreadableVolumes == 0)  // verschlüsselte Daten: Stichprobe nicht aussagekräftig
            for (auto& line : DiagnoseDisk(disk, nullptr)) cat.notes.push_back(line);
    }
    if (progress) progress("Fertig eingelesen", cat.fileCount());
    return true;
}

}  // namespace fsr

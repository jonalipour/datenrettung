// Tiefensuche ("File Carving") und Diagnose.
//
// Wenn das Dateisystem zerstört ist (formatiert, Verwaltungsdaten überschrieben,
// unbekanntes Format), findet die Tiefensuche Dateien trotzdem: Sie prüft jeden
// Sektor auf typische Dateianfänge (JPEG, PNG, MP4/MOV, PDF, Office, ...) und
// bestimmt die Länge aus dem inneren Aufbau der Datei. Dateinamen und Ordner gehen
// dabei verloren; Fotos und Videos werden nach Aufnahmedatum benannt.
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "bitlocker.h"
#include "fs_internal.h"

namespace fsr {

namespace {

constexpr i64 kSector = 512;

std::uint32_t BE32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
}
std::uint64_t BE64(const std::uint8_t* p) { return (static_cast<std::uint64_t>(BE32(p)) << 32) | BE32(p + 4); }
std::uint16_t BE16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }

// Liest ab 'off' in kleinen Stücken (für die Längenbestimmung)
class Cursor {
public:
    Cursor(Source& s, i64 start, i64 limit) : s_(s), base_(start), limit_(limit) {}
    // Liefert Zeiger auf n Bytes ab Position pos (relativ zum Dateianfang) oder nullptr
    const std::uint8_t* at(i64 pos, std::size_t n) {
        if (pos < 0 || base_ + pos + static_cast<i64>(n) > s_.size() || pos + static_cast<i64>(n) > limit_) return nullptr;
        if (pos < bufPos_ || pos + static_cast<i64>(n) > bufPos_ + static_cast<i64>(buf_.size()) || buf_.empty()) {
            std::size_t want = std::max<std::size_t>(n, 256 * 1024);
            want = static_cast<std::size_t>(std::min<i64>(static_cast<i64>(want), s_.size() - (base_ + pos)));
            buf_.resize(want);
            bufPos_ = pos;
            bad_ += s_.read(base_ + pos, buf_.data(), want);
        }
        return buf_.data() + (pos - bufPos_);
    }
    i64 bad() const { return bad_; }

private:
    Source& s_;
    i64 base_, limit_;
    std::vector<std::uint8_t> buf_;
    i64 bufPos_ = 0;
    i64 bad_ = 0;
};

struct Hit {
    std::string ext;
    i64 size = 0;
    std::int64_t time = 0;  // FILETIME, 0 = unbekannt
    bool guessed = false;
};

std::int64_t UnixToFileTime(std::int64_t unixSec) { return (unixSec + 11644473600LL) * 10000000LL; }

std::int64_t ParseExifDate(const char* s) {
    // "YYYY:MM:DD HH:MM:SS"
    int Y, M, D, h, m, sec;
    if (std::sscanf(s, "%4d:%2d:%2d %2d:%2d:%2d", &Y, &M, &D, &h, &m, &sec) != 6 || Y < 1980 || M < 1 || M > 12 || D < 1 || D > 31)
        return 0;
    std::uint16_t date = static_cast<std::uint16_t>(((Y - 1980) << 9) | (M << 5) | D);
    std::uint16_t time = static_cast<std::uint16_t>((h << 11) | (m << 5) | (sec / 2));
    return DosTimeToFileTime(date, time, (sec % 2) * 1000);
}

// ---------------------------------------------------------------- JPEG

std::int64_t ExifDate(const std::uint8_t* app1, std::size_t len) {
    if (len < 14 || std::memcmp(app1, "Exif\0\0", 6) != 0) return 0;
    const std::uint8_t* t = app1 + 6;
    std::size_t tl = len - 6;
    bool le = t[0] == 'I';
    auto u16 = [&](std::size_t o) -> std::uint32_t { return o + 2 <= tl ? (le ? U16(t + o) : BE16(t + o)) : 0; };
    auto u32 = [&](std::size_t o) -> std::uint32_t { return o + 4 <= tl ? (le ? U32(t + o) : BE32(t + o)) : 0; };
    auto findTag = [&](std::uint32_t ifd, std::uint16_t tag, std::uint32_t& val, std::uint32_t& count) {
        std::uint32_t n = u16(ifd);
        for (std::uint32_t i = 0; i < n && i < 512; ++i) {
            std::size_t e = ifd + 2 + i * 12;
            if (e + 12 > tl) break;
            if (u16(e) == tag) {
                count = u32(e + 4);
                val = u32(e + 8);
                return true;
            }
        }
        return false;
    };
    std::uint32_t ifd0 = u32(4), val = 0, cnt = 0;
    if (ifd0 == 0 || ifd0 >= tl) return 0;
    std::uint32_t exif = 0;
    if (findTag(ifd0, 0x8769, exif, cnt) && exif < tl && findTag(exif, 0x9003, val, cnt) && cnt >= 19 && val + 19 <= tl)
        return ParseExifDate(reinterpret_cast<const char*>(t + val));
    if (findTag(ifd0, 0x0132, val, cnt) && cnt >= 19 && val + 19 <= tl) return ParseExifDate(reinterpret_cast<const char*>(t + val));
    return 0;
}

bool SizeJpeg(Cursor& c, Hit& h) {
    i64 pos = 2;
    for (int guard = 0; guard < 100000; ++guard) {
        const std::uint8_t* p = c.at(pos, 4);
        if (!p) return false;
        if (p[0] != 0xFF) return false;
        std::uint8_t m = p[1];
        if (m == 0xFF) {  // Füllbytes
            ++pos;
            continue;
        }
        if (m == 0xD9) {
            h.size = pos + 2;
            return true;
        }
        if ((m >= 0xD0 && m <= 0xD7) || m == 0x01) {
            pos += 2;
            continue;
        }
        std::uint16_t len = BE16(p + 2);
        if (len < 2) return false;
        if (m == 0xE1 && h.time == 0) {
            const std::uint8_t* seg = c.at(pos + 4, std::min<std::size_t>(len - 2, 65533));
            if (seg) h.time = ExifDate(seg, len - 2u);
        }
        pos += 2 + len;
        if (m == 0xDA) {
            // komprimierte Bilddaten bis zum nächsten echten Marker überspringen
            for (;;) {
                const std::uint8_t* q = c.at(pos, 4096);
                std::size_t n = 4096;
                if (!q) {
                    q = c.at(pos, 2);
                    n = 2;
                    if (!q) return false;
                }
                std::size_t i = 0;
                for (; i + 1 < n; ++i)
                    if (q[i] == 0xFF && q[i + 1] != 0x00 && !(q[i + 1] >= 0xD0 && q[i + 1] <= 0xD7) && q[i + 1] != 0xFF) break;
                if (i + 1 < n) {
                    pos += static_cast<i64>(i);
                    break;
                }
                pos += static_cast<i64>(n) - 1;
                if (pos > (i64(200) << 20)) return false;
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------- PNG / GIF / BMP

bool SizePng(Cursor& c, Hit& h) {
    i64 pos = 8;
    for (int guard = 0; guard < 1000000; ++guard) {
        const std::uint8_t* p = c.at(pos, 8);
        if (!p) return false;
        std::uint32_t len = BE32(p);
        for (int k = 4; k < 8; ++k)
            if (!std::isalpha(p[k])) return false;
        pos += 12 + static_cast<i64>(len);
        if (std::memcmp(p + 4, "IEND", 4) == 0) {
            h.size = pos;
            return true;
        }
        if (pos > (i64(500) << 20)) return false;
    }
    return false;
}

bool SizeGif(Cursor& c, Hit& h) {
    // Bis zum Trailer 0x3B nach den Blöcken
    const std::uint8_t* p = c.at(0, 13);
    if (!p) return false;
    i64 pos = 13;
    if (p[10] & 0x80) pos += 3 * (i64(1) << ((p[10] & 7) + 1));
    for (int guard = 0; guard < 1000000; ++guard) {
        const std::uint8_t* b = c.at(pos, 1);
        if (!b) return false;
        if (b[0] == 0x3B) {
            h.size = pos + 1;
            return true;
        }
        if (b[0] == 0x21) {  // Erweiterung
            pos += 2;
        } else if (b[0] == 0x2C) {  // Bild
            const std::uint8_t* d = c.at(pos, 10);
            if (!d) return false;
            pos += 10;
            if (d[9] & 0x80) pos += 3 * (i64(1) << ((d[9] & 7) + 1));
            pos += 1;  // LZW-Minimum
        } else {
            return false;
        }
        for (;;) {  // Unterblöcke
            const std::uint8_t* s = c.at(pos, 1);
            if (!s) return false;
            pos += 1 + s[0];
            if (s[0] == 0) break;
        }
    }
    return false;
}

// ---------------------------------------------------------------- ISO-Medien (MP4, MOV, HEIC, CR3, 3GP)

bool SizeBmff(Cursor& c, Hit& h) {
    i64 pos = 0;
    bool haveMoov = false, haveMdat = false;
    for (int guard = 0; guard < 100000; ++guard) {
        const std::uint8_t* p = c.at(pos, 16);
        if (!p) break;
        std::uint64_t sz = BE32(p);
        bool printable = true;
        for (int k = 4; k < 8; ++k)
            if (p[k] < 0x20 || p[k] > 0x7E) printable = false;
        if (!printable) break;
        if (sz == 1) sz = BE64(p + 8);
        if (sz < 8) break;
        if (std::memcmp(p + 4, "moov", 4) == 0) {
            haveMoov = true;
            // Aufnahmedatum aus mvhd (Sekunden seit 1904)
            const std::uint8_t* m = c.at(pos + 8, 40);
            if (m && std::memcmp(m + 4, "mvhd", 4) == 0) {
                std::uint64_t t = m[8] == 1 ? BE64(m + 12) : BE32(m + 12);
                if (t > 2082844800ULL + 315532800ULL && t < 2082844800ULL + 4102444800ULL)
                    h.time = UnixToFileTime(static_cast<std::int64_t>(t) - 2082844800LL);
            }
        }
        if (std::memcmp(p + 4, "mdat", 4) == 0) haveMdat = true;
        pos += static_cast<i64>(sz);
        if (pos > (i64(256) << 30)) return false;
    }
    if (!haveMoov && !haveMdat) return false;
    h.size = pos;
    return pos > 16;
}

// ---------------------------------------------------------------- RIFF (AVI, WAV, WEBP)

bool SizeRiff(Cursor& c, Hit& h) {
    const std::uint8_t* p = c.at(0, 12);
    if (!p) return false;
    h.size = static_cast<i64>(U32(p + 4)) + 8;
    return h.size > 12;
}

// ---------------------------------------------------------------- PDF

bool SizePdf(Cursor& c, Hit& h) {
    i64 lastEof = -1;
    for (i64 pos = 0; pos < (i64(512) << 20); pos += kSector) {
        const std::uint8_t* p = c.at(pos, kSector);
        if (!p) break;
        if (pos > 0) {
            bool zero = true;
            for (int i = 0; i < kSector && zero; ++i) zero = p[i] == 0;
            bool otherFile = (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) || std::memcmp(p, "%PDF-", 5) == 0 ||
                             std::memcmp(p, "PK\x03\x04", 4) == 0 || std::memcmp(p + 4, "ftyp", 4) == 0;
            if ((zero || otherFile) && lastEof >= 0) break;
        }
        // "%%EOF" kann über eine Sektorgrenze reichen
        const std::uint8_t* q = c.at(pos, kSector + 8);
        std::size_t n = q ? kSector + 4 : kSector;
        if (!q) q = p;
        for (std::size_t i = 0; i + 5 <= n; ++i)
            if (q[i] == '%' && std::memcmp(q + i, "%%EOF", 5) == 0) lastEof = pos + static_cast<i64>(i);
    }
    if (lastEof < 0) return false;
    i64 end = lastEof + 5;
    const std::uint8_t* t = c.at(end, 2);
    if (t && (t[0] == '\r' || t[0] == '\n')) end += (t[0] == '\r' && t[1] == '\n') ? 2 : 1;
    h.size = end;
    return true;
}

// ---------------------------------------------------------------- ZIP / Office

bool SizeZip(Cursor& c, Hit& h) {
    for (i64 pos = 0; pos < (i64(1) << 30); pos += 4096) {
        const std::uint8_t* p = c.at(pos, 4096 + 22);
        std::size_t n = 4096;
        if (!p) {
            p = c.at(pos, 22);
            n = 1;
            if (!p) return false;
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (p[i] != 'P' || std::memcmp(p + i, "PK\x05\x06", 4) != 0) continue;
            i64 eocd = pos + static_cast<i64>(i);
            std::uint32_t cdSize = U32(p + i + 12), cdOff = U32(p + i + 16);
            std::uint16_t comment = U16(p + i + 20);
            if (static_cast<i64>(cdOff) + cdSize != eocd) continue;  // gehört nicht zu dieser Datei
            h.size = eocd + 22 + comment;
            // Office-Typ an den Namen im Inhaltsverzeichnis erkennen
            const std::uint8_t* cd = c.at(cdOff, std::min<std::uint32_t>(cdSize, 1u << 20));
            if (cd) {
                std::string names(reinterpret_cast<const char*>(cd), std::min<std::uint32_t>(cdSize, 1u << 20));
                if (names.find("word/") != std::string::npos) h.ext = "docx";
                else if (names.find("xl/") != std::string::npos) h.ext = "xlsx";
                else if (names.find("ppt/") != std::string::npos) h.ext = "pptx";
                else if (names.find("META-INF/container.xml") != std::string::npos) h.ext = "epub";
                else if (names.find("content.xml") != std::string::npos) h.ext = "odt";
            }
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- MP3

int Mp3FrameLen(const std::uint8_t* p) {
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return 0;
    int ver = (p[1] >> 3) & 3, layer = (p[1] >> 1) & 3, bri = p[2] >> 4, sri = (p[2] >> 2) & 3, pad = (p[2] >> 1) & 1;
    if (ver == 1 || layer != 1 || bri == 0 || bri == 15 || sri == 3) return 0;  // nur Layer III
    static const int br1[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const int br2[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static const int sr[3][3] = {{11025, 12000, 8000}, {0, 0, 0}, {22050, 24000, 16000}};
    static const int sr1[3] = {44100, 48000, 32000};
    int rate = ver == 3 ? sr1[sri] : sr[ver][sri];
    int kbps = ver == 3 ? br1[bri] : br2[bri];
    if (!rate) return 0;
    return ver == 3 ? 144000 * kbps / rate + pad : 72000 * kbps / rate + pad;
}

bool SizeMp3(Cursor& c, Hit& h) {
    const std::uint8_t* p = c.at(0, 10);
    if (!p) return false;
    i64 pos = 10 + ((p[6] & 0x7F) << 21 | (p[7] & 0x7F) << 14 | (p[8] & 0x7F) << 7 | (p[9] & 0x7F));
    int frames = 0;
    for (; frames < 2000000; ++frames) {
        const std::uint8_t* f = c.at(pos, 4);
        if (!f) break;
        int len = Mp3FrameLen(f);
        if (len <= 0) break;
        pos += len;
    }
    const std::uint8_t* t = c.at(pos, 3);
    if (t && std::memcmp(t, "TAG", 3) == 0) pos += 128;
    if (frames < 10) return false;
    h.size = pos;
    return true;
}

// ---------------------------------------------------------------- MKV / WEBM

bool ReadVint(const std::uint8_t* p, int& len, std::uint64_t& val) {
    int l = 1;
    while (l <= 8 && !(p[0] & (0x80 >> (l - 1)))) ++l;
    if (l > 8) return false;
    val = p[0] & (0xFF >> l);
    for (int i = 1; i < l; ++i) val = (val << 8) | p[i];
    len = l;
    return true;
}

bool SizeMkv(Cursor& c, Hit& h) {
    const std::uint8_t* p = c.at(0, 64);
    if (!p) return false;
    int l = 0;
    std::uint64_t v = 0;
    if (!ReadVint(p + 4, l, v)) return false;
    i64 pos = 4 + l + static_cast<i64>(v);  // nach dem EBML-Kopf
    const std::uint8_t* s = c.at(pos, 12);
    if (!s || BE32(s) != 0x18538067) return false;  // Segment
    if (!ReadVint(s + 4, l, v)) return false;
    if (v == (std::uint64_t(1) << (7 * l)) - 1) return false;  // unbekannte Länge
    h.size = pos + 4 + l + static_cast<i64>(v);
    std::string head(reinterpret_cast<const char*>(p), 64);
    if (head.find("webm") != std::string::npos) h.ext = "webm";
    return true;
}

// ---------------------------------------------------------------- 7z, OLE (DOC/XLS/PPT/MSG)

bool Size7z(Cursor& c, Hit& h) {
    const std::uint8_t* p = c.at(0, 32);
    if (!p) return false;
    std::uint64_t off = U64(p + 12), len = U64(p + 20);
    if (off > (std::uint64_t(64) << 30) || len > (std::uint64_t(1) << 30)) return false;
    h.size = 32 + static_cast<i64>(off + len);
    return true;
}

bool SizeOle(Cursor& c, Hit& h) {
    const std::uint8_t* p = c.at(0, 512);
    if (!p) return false;
    int shift = U16(p + 30);
    if (shift != 9 && shift != 12) return false;
    i64 ss = i64(1) << shift;
    std::uint32_t nFat = U32(p + 44);
    if (nFat == 0 || nFat > 109) nFat = std::min<std::uint32_t>(nFat, 109);
    std::uint32_t dirStart = U32(p + 48);
    i64 maxSec = static_cast<i64>(dirStart);
    for (std::uint32_t i = 0; i < nFat; ++i) {
        std::uint32_t fs = U32(p + 76 + 4 * i);
        if (fs >= 0xFFFFFFFA) continue;
        maxSec = std::max<i64>(maxSec, fs);
        const std::uint8_t* f = c.at((static_cast<i64>(fs) + 1) * ss, static_cast<std::size_t>(ss));
        if (!f) return false;
        for (i64 k = 0; k < ss / 4; ++k)
            if (U32(f + 4 * k) != 0xFFFFFFFF) maxSec = std::max<i64>(maxSec, static_cast<i64>(i) * (ss / 4) + k);
    }
    h.size = (maxSec + 2) * ss;
    // Typ am Namen im Verzeichnis erkennen
    const std::uint8_t* d = c.at((static_cast<i64>(dirStart) + 1) * ss, static_cast<std::size_t>(ss));
    if (d) {
        std::string names;
        for (i64 k = 0; k + 1 < ss; k += 2) names += static_cast<char>(d[k] ? d[k] : ' ');
        if (names.find("WordDocument") != std::string::npos) h.ext = "doc";
        else if (names.find("Workbook") != std::string::npos || names.find("Book") != std::string::npos) h.ext = "xls";
        else if (names.find("PowerPoint") != std::string::npos) h.ext = "ppt";
        else if (names.find("__substg1.0") != std::string::npos) h.ext = "msg";
    }
    return h.size > 512;
}

// ---------------------------------------------------------------- Erkennen

enum class Sig { None, Jpeg, Png, Gif, Bmp, Tiff, Bmff, Riff, Pdf, Zip, Mp3, Mkv, SevenZ, Ole, Rar, Psd };

Sig Match(const std::uint8_t* p, std::string& ext) {
    if (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF && (p[3] >= 0xDB || p[3] == 0xC0 || p[3] == 0xC4)) {
        ext = "jpg";
        return Sig::Jpeg;
    }
    if (std::memcmp(p, "\x89PNG\r\n\x1A\n", 8) == 0) {
        ext = "png";
        return Sig::Png;
    }
    if (std::memcmp(p, "GIF87a", 6) == 0 || std::memcmp(p, "GIF89a", 6) == 0) {
        ext = "gif";
        return Sig::Gif;
    }
    if (p[0] == 'B' && p[1] == 'M' && U32(p + 6) == 0 && U32(p + 10) >= 26 && U32(p + 10) < 4096 && U32(p + 2) > 1024 &&
        U32(p + 2) < (200u << 20) && U32(p + 14) >= 12 && U32(p + 14) <= 124) {
        ext = "bmp";
        return Sig::Bmp;
    }
    if (std::memcmp(p + 4, "ftyp", 4) == 0 && BE32(p) >= 12 && BE32(p) <= 256) {
        std::string brand(reinterpret_cast<const char*>(p + 8), 4);
        if (brand == "qt  ") ext = "mov";
        else if (brand == "heic" || brand == "heix" || brand == "mif1" || brand == "msf1" || brand == "hevc") ext = "heic";
        else if (brand == "M4A " || brand == "M4B ") ext = "m4a";
        else if (brand == "crx ") ext = "cr3";
        else if (brand.compare(0, 3, "3gp") == 0 || brand.compare(0, 3, "3g2") == 0) ext = "3gp";
        else ext = "mp4";
        return Sig::Bmff;
    }
    if (std::memcmp(p, "RIFF", 4) == 0) {
        if (std::memcmp(p + 8, "AVI ", 4) == 0) ext = "avi";
        else if (std::memcmp(p + 8, "WAVE", 4) == 0) ext = "wav";
        else if (std::memcmp(p + 8, "WEBP", 4) == 0) ext = "webp";
        else return Sig::None;
        return Sig::Riff;
    }
    if (std::memcmp(p, "%PDF-1.", 7) == 0 || std::memcmp(p, "%PDF-2.", 7) == 0) {
        ext = "pdf";
        return Sig::Pdf;
    }
    if (std::memcmp(p, "PK\x03\x04", 4) == 0 && p[4] >= 10 && p[4] <= 63) {
        ext = "zip";
        return Sig::Zip;
    }
    if (std::memcmp(p, "ID3", 3) == 0 && p[3] >= 2 && p[3] <= 4 && !(p[6] & 0x80)) {
        ext = "mp3";
        return Sig::Mp3;
    }
    if (std::memcmp(p, "\x1A\x45\xDF\xA3", 4) == 0) {
        ext = "mkv";
        return Sig::Mkv;
    }
    if (std::memcmp(p, "7z\xBC\xAF\x27\x1C", 6) == 0) {
        ext = "7z";
        return Sig::SevenZ;
    }
    if (std::memcmp(p, "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8) == 0) {
        ext = "doc";
        return Sig::Ole;
    }
    if ((std::memcmp(p, "II*\0", 4) == 0 && U32(p + 4) >= 8 && U32(p + 4) < 4096) ||
        (std::memcmp(p, "MM\0*", 4) == 0 && BE32(p + 4) >= 8 && BE32(p + 4) < 4096)) {
        ext = (p[8] == 'C' && p[9] == 'R') ? "cr2" : "tif";
        return Sig::Tiff;
    }
    return Sig::None;
}

bool Measure(Sig s, Cursor& c, Hit& h) {
    switch (s) {
    case Sig::Jpeg: return SizeJpeg(c, h);
    case Sig::Png: return SizePng(c, h);
    case Sig::Gif: return SizeGif(c, h);
    case Sig::Bmp: {
        const std::uint8_t* p = c.at(0, 6);
        if (!p) return false;
        h.size = U32(p + 2);
        return true;
    }
    case Sig::Bmff: return SizeBmff(c, h);
    case Sig::Riff: return SizeRiff(c, h);
    case Sig::Pdf: return SizePdf(c, h);
    case Sig::Zip: return SizeZip(c, h);
    case Sig::Mp3: return SizeMp3(c, h);
    case Sig::Mkv: return SizeMkv(c, h);
    case Sig::SevenZ: return Size7z(c, h);
    case Sig::Ole: return SizeOle(c, h);
    default: return false;
    }
}

std::string Name(const Hit& h, i64 offset, Category cat) {
    char buf[96];
    const char* kind = cat == CatImage ? "Foto" : cat == CatVideo ? "Video" : cat == CatAudio ? "Audio" : "Datei";
    if (h.time > 0) {
        std::int64_t unixSec = h.time / 10000000LL - 11644473600LL;
        std::time_t tt = static_cast<std::time_t>(unixSec);
        std::tm tmv{};
#ifdef _WIN32
        gmtime_s(&tmv, &tt);
#else
        gmtime_r(&tt, &tmv);
#endif
        std::snprintf(buf, sizeof buf, "%s %04d-%02d-%02d %02d-%02d-%02d.%s", kind, tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                      tmv.tm_hour, tmv.tm_min, tmv.tm_sec, h.ext.c_str());
    } else {
        std::snprintf(buf, sizeof buf, "%s Sektor %lld.%s", kind, static_cast<long long>(offset / kSector), h.ext.c_str());
    }
    return buf;
}

}  // namespace

// ================================================================ Tiefensuche

bool CarveDisk(Source& raw, const rescue::RangeMap* missing, Catalog& cat,
               const std::function<bool(i64 done, i64 total, std::size_t found)>& progress) {
    // in entsperrten BitLocker-Laufwerken im entschlüsselten Inhalt suchen
    DecryptView view(raw);
    Source& disk = view.source();
    // Bereiche von Dateien, die das Dateisystem schon kennt, auslassen – sonst tauchen
    // Fotos doppelt auf, dazu ihre eingebetteten Vorschaubilder als eigene Funde.
    // Überschriebene gelöschte Dateien zählen nicht: dort liegen jetzt andere Daten.
    rescue::RangeMap owned;
    for (const auto& n : cat.nodes) {
        if (n.isDir() || (n.flags & NodeOverwritten)) continue;
        for (const auto& e : n.extents)
            if (e.diskOffset >= 0 && e.length > 0) owned.add(e.diskOffset, e.diskOffset + e.length);
    }

    Node root;
    root.name = "Tiefensuche (Dateien ohne Namen)";
    root.flags = NodeDir | NodeVolume | NodeVirtual;
    std::int32_t rootIdx = cat.add(root);
    std::int32_t folders[CatCount];
    for (int i = 0; i < CatCount; ++i) folders[i] = -1;
    auto folderFor = [&](Category c) {
        if (folders[c] < 0) {
            Node f;
            f.name = CategoryName(c);
            f.flags = NodeDir | NodeVirtual;
            f.parent = rootIdx;
            folders[c] = cat.add(f);
        }
        return folders[c];
    };

    const i64 total = disk.size();
    const std::size_t chunk = 8 << 20;
    std::vector<std::uint8_t> buf(chunk + 64);
    std::size_t found = 0;
    i64 pos = 0;
    while (pos < total) {
        if (progress && !progress(pos, total, found)) return false;
        i64 len = std::min<i64>(static_cast<i64>(chunk), total - pos);
        // Abschnitte, die im Abbild fehlen, überspringen
        if (missing && missing->bytesIn(pos, pos + len) == len) {
            pos += len;
            continue;
        }
        std::memset(buf.data(), 0, buf.size());
        disk.read(pos, buf.data(), static_cast<std::size_t>(std::min<i64>(len + 64, total - pos)));
        i64 next = pos + len;
        for (i64 o = 0; o < len; o += kSector) {
            std::string ext;
            Sig s = Match(buf.data() + o, ext);
            if (s == Sig::None) continue;
            i64 abs = pos + o;
            if (owned.contains(abs)) continue;
            Hit h;
            h.ext = ext;
            Cursor c(disk, abs, total - abs);
            if (!Measure(s, c, h) || h.size <= 0 || h.size > total - abs) {
                if (s != Sig::Tiff) continue;
                // TIFF/RAW: Länge nicht sicher bestimmbar -> bis max. 64 MB, wird unten begrenzt
                h.size = std::min<i64>(i64(64) << 20, total - abs);
                h.guessed = true;
            }
            Node n;
            n.size = h.size;
            n.category = CategoryFromName("x." + h.ext);
            n.name = Name(h, abs, n.category);
            n.modified = n.created = h.time;
            n.flags = h.guessed ? static_cast<std::uint32_t>(NodeGuessed) : 0u;
            n.extents.push_back(Extent{0, abs, h.size});
            n.parent = folderFor(n.category);
            cat.add(std::move(n));
            ++found;
            // hinter die gefundene Datei springen (eingebettete Vorschaubilder nicht doppelt zählen)
            if (!h.guessed) {
                i64 after = abs + ((h.size + kSector - 1) / kSector) * kSector;
                if (after >= pos + len) {
                    next = after;
                    break;
                }
                o = after - pos - kSector;
            }
        }
        pos = std::max(next, pos + len);
    }
    if (progress) progress(total, total, found);
    cat.finish();
    return true;
}

// ================================================================ Diagnose

std::vector<std::string> DiagnoseDisk(Source& disk, const rescue::RangeMap* missing) {
    std::vector<std::string> out;
    const i64 size = disk.size();
    out.push_back("Datenträgergröße: " + FormatSize(size));
    std::uint8_t s0[512];
    i64 bad0 = disk.read(0, s0, sizeof s0);
    bool zero0 = std::all_of(s0, s0 + 512, [](std::uint8_t b) { return b == 0; });
    auto hex = [](const std::uint8_t* p, int n) {
        std::string r;
        char b[4];
        for (int i = 0; i < n; ++i) {
            std::snprintf(b, sizeof b, "%02X ", p[i]);
            r += b;
        }
        return r;
    };
    if (bad0) out.push_back("Sektor 0 (Partitionstabelle) ist unlesbar.");
    else if (zero0) out.push_back("Sektor 0 (Partitionstabelle) enthält nur Nullen.");
    else if (DetectFs(s0, nullptr) != FsType::Unknown) out.push_back("Sektor 0: Dateisystem ohne Partitionstabelle (wie bei vielen USB-Sticks).");
    else if (s0[510] == 0x55 && s0[511] == 0xAA) {
        out.push_back("Sektor 0: gültige Signatur 55 AA.");
        for (int i = 0; i < 4; ++i) {
            const std::uint8_t* e = s0 + 446 + 16 * i;
            if (e[4] == 0) continue;
            i64 start = static_cast<i64>(U32(e + 8)) * 512, len = static_cast<i64>(U32(e + 12)) * 512;
            char b[160];
            std::snprintf(b, sizeof b, "Partition %d: Typ 0x%02X ab %s, Größe %s", i + 1, e[4], FormatSize(start).c_str(),
                          FormatSize(len).c_str());
            std::string line = b;
            if (e[4] != 0xEE && start > 0 && start < size) {
                std::uint8_t bs[512];
                disk.read(start, bs, sizeof bs);
                i64 vl = 0;
                FsType t = DetectFs(bs, &vl);
                bool z = std::all_of(bs, bs + 512, [](std::uint8_t x) { return x == 0; });
                line += t == FsType::Unknown ? (z ? " – Bootsektor leer (nur Nullen)" : " – Bootsektor unbekannt: " + hex(bs, 16))
                                             : " – Dateisystem erkannt";
            }
            out.push_back(line);
        }
    } else {
        out.push_back("Sektor 0: keine Partitionstabelle. Anfang: " + hex(s0, 16));
    }
    // Stichproben über den ganzen Datenträger
    const int samples = 256;
    int zeros = 0, ffs = 0, unread = 0, data = 0;
    std::vector<std::uint8_t> b(4096);
    for (int i = 0; i < samples; ++i) {
        i64 off = ((size - 4096) / samples) * i;
        off -= off % 4096;
        if (missing && missing->bytesIn(off, off + 4096) == 4096) {
            ++unread;
            continue;
        }
        if (disk.read(off, b.data(), b.size()) >= 4096) {
            ++unread;
            continue;
        }
        if (std::all_of(b.begin(), b.end(), [](std::uint8_t x) { return x == 0; })) ++zeros;
        else if (std::all_of(b.begin(), b.end(), [](std::uint8_t x) { return x == 0xFF; })) ++ffs;
        else ++data;
    }
    char line[200];
    std::snprintf(line, sizeof line,
                  "Stichprobe an %d Stellen: %d %% nur Nullen, %d %% nur FF, %d %% mit Daten, %d %% unlesbar/nicht gesichert.", samples,
                  zeros * 100 / samples, ffs * 100 / samples, data * 100 / samples, unread * 100 / samples);
    out.push_back(line);
    if (zeros + ffs > samples * 95 / 100)
        out.push_back("Der Datenträger liefert praktisch nur leere Sektoren. Typisch für eine SD-Karte/einen Stick mit defektem "
                      "Controller, der keine Daten mehr herausgibt, oder für einen gelöschten/formatierten Datenträger mit TRIM. "
                      "Dann kann keine Software etwas zurückholen – nur ein Labor (Chip-Off).");
    else if (unread > samples / 2)
        out.push_back("Ein großer Teil ist unlesbar oder noch nicht gesichert. Erst „Komplett sichern“ abschließen, dann die "
                      "Tiefensuche starten.");
    else if (data > 0)
        out.push_back("Es sind Daten vorhanden – die Tiefensuche findet Fotos, Videos und Dokumente anhand ihres Inhalts.");
    return out;
}

}  // namespace fsr

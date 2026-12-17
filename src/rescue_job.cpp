#include "rescue_job.h"

#include "fs/catalog.h"

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <memory>
#include <mutex>
#include <vector>

using rescue::i64;
using rescue::PassResult;
using rescue::RangeMap;
using rescue::ReadStatus;
using namespace winio;

namespace job {

std::atomic<bool> g_paused(false);
std::atomic<bool> g_cancel(false);

// ================================================================ Protokoll

namespace {

std::mutex g_logMutex;
HANDLE g_logFile = INVALID_HANDLE_VALUE;
std::function<void(const std::wstring&)> g_logUi;

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring TimeStamp(bool withDate) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t buf[48];
    if (withDate)
        swprintf(buf, 48, L"%02d.%02d.%04d %02d:%02d:%02d", st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute, st.wSecond);
    else
        swprintf(buf, 48, L"[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

void OpenLogFile(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logFile = CreateFileW(ToLongPath(path).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        if (GetFileSizeEx(g_logFile, &size) && size.QuadPart == 0) {
            DWORD n;
            WriteFile(g_logFile, "\xEF\xBB\xBF", 3, &n, nullptr);  // UTF-8 BOM für Notepad
        }
    }
}

void CloseLogFile() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile != INVALID_HANDLE_VALUE) CloseHandle(g_logFile);
    g_logFile = INVALID_HANDLE_VALUE;
}

bool WriteTextFile(const std::wstring& path, const std::string& content, DWORD attributes) {
    std::wstring p = ToLongPath(path);
    DWORD old = GetFileAttributesW(p.c_str());
    if (old != INVALID_FILE_ATTRIBUTES && (old & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, attributes, nullptr);
    if (h == INVALID_HANDLE_VALUE && old != INVALID_FILE_ATTRIBUTES) {
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
        h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, attributes, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    bool ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &n, nullptr) && n == content.size();
    ok = FlushFileBuffers(h) && ok;
    CloseHandle(h);
    return ok;
}

bool ReadTextFile(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(ToLongPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart < (64 << 20);
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD n = 0;
        ok = out.empty() || (ReadFile(h, &out[0], static_cast<DWORD>(out.size()), &n, nullptr) && n == out.size());
    }
    CloseHandle(h);
    return ok;
}

bool FileExists(const std::wstring& p) {
    return GetFileAttributesW(ToLongPath(p).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool CreateDirs(const std::wstring& dir) {
    std::wstring p = ToLongPath(dir);
    DWORD a = GetFileAttributesW(p.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    std::wstring parent = ParentPath(dir);
    if (!parent.empty() && parent != dir) CreateDirs(parent);
    return CreateDirectoryW(p.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

std::wstring Lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), ::towlower);
    return s;
}

std::wstring NormalizedFull(const std::wstring& p) {
    std::wstring s = ToLongPath(p);
    while (s.size() > 7 && s.back() == L'\\') s.pop_back();
    return Lower(s);
}

bool EndsWithI(const std::wstring& s, const std::wstring& suffix) {
    return s.size() >= suffix.size() && Lower(s.substr(s.size() - suffix.size())) == Lower(suffix);
}

const wchar_t* kMapSuffix = L".rettung-map";

}  // namespace

void Log(const std::wstring& line) {
    std::wstring full = TimeStamp(false) + line;
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        std::string u = ToUtf8(full + L"\r\n");
        DWORD n;
        WriteFile(g_logFile, u.data(), static_cast<DWORD>(u.size()), &n, nullptr);
    }
    if (g_logUi) g_logUi(full);
}

// ================================================================ Prüfung

static bool IsDirectory(const std::wstring& p) {
    DWORD a = GetFileAttributesW(ToLongPath(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring Validate(const JobConfig& cfg, std::wstring& warning) {
    warning.clear();
    if (cfg.src.empty() || cfg.dst.empty()) return L"Bitte Quelle und Ziel angeben.";
    if (IsDevicePath(cfg.dst)) return L"Das Ziel muss ein Ordner oder eine Datei sein, kein Laufwerk.";
    std::wstring s = NormalizedFull(cfg.src), d = NormalizedFull(cfg.dst);
    if (s == d) return L"Quelle und Ziel dürfen nicht identisch sein.";
    if (!IsDevicePath(cfg.src) && d.rfind(s + L"\\", 0) == 0)
        return L"Das Ziel liegt innerhalb der Quelle. Bitte ein Ziel auf einem anderen, intakten Laufwerk wählen.";
    if (!IsDevicePath(cfg.src)) {
        std::wstring vs = VolumeOf(cfg.src), vd = VolumeOf(cfg.dst);
        if (!vs.empty() && vs == vd)
            warning = L"Quelle und Ziel liegen auf demselben Laufwerk (" + vs +
                      L").\nAuf eine defekte Platte zu schreiben kann weitere Daten zerstören!";
    }
    return L"";
}

// ================================================================ Ablauf

namespace {

struct FileTask {
    std::wstring src, dst, rel;
    DirEntry info;
    bool isDevice = false;
};

enum class Outcome { Complete, Damaged, Skipped, Failed, Stopped, Fatal };

// ================================================================ Live-Quelle
// Liefert dem Dateisystem-Leser Daten direkt vom (defekten) Laufwerk: was noch fehlt,
// wird mit allen Schutzmechanismen gelesen und ins Abbild geschrieben, dann aus dem
// Abbild gelesen. So werden die Verwaltungsdaten zuerst gesichert.
class LiveSource : public fsr::Source {
public:
    LiveSource(WinReader& r, rescue::Writer& w, RangeMap& map, const rescue::Config& cfg, const rescue::Hooks& hooks,
               const std::wstring& image, i64 size)
        : r_(r), w_(w), map_(map), cfg_(cfg), hooks_(hooks), image_(image), size_(size) {}
    ~LiveSource() override {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    }
    PassResult result = PassResult::Done;

    i64 size() const override { return size_; }

    i64 read(i64 off, void* buf, std::size_t len) override {
        auto* b = static_cast<std::uint8_t*>(buf);
        std::memset(b, 0, len);
        if (off < 0 || off >= size_) return static_cast<i64>(len);
        i64 end = std::min(off + static_cast<i64>(len), size_);
        const i64 g = 64 * 1024;
        i64 a = (off / g) * g, z = std::min(size_, ((end + g - 1) / g) * g);
        // jeden fehlenden Bereich nur einmal versuchen (defekte Stellen nicht mehrfach quälen)
        if (result == PassResult::Done && hasUntried(a, z)) fetch(a, z);
        readImage(off, b, static_cast<std::size_t>(end - off));
        i64 bad = static_cast<i64>(len) - (end - off);
        map_.forEachIn(off, end, [&](i64 s, i64 e) {
            std::memset(b + (s - off), 0, static_cast<std::size_t>(e - s));
            bad += e - s;
        });
        return bad;
    }

private:
    bool hasUntried(i64 a, i64 z) const {
        bool found = false;
        map_.forEachIn(a, z, [&](i64 s, i64 e) {
            if (!found && tried_.bytesIn(s, e) < e - s) found = true;
        });
        return found;
    }
    void fetch(i64 a, i64 z) {
        // nur das holen, was noch nie versucht wurde; schon versuchte (defekte) Stellen bleiben fehlend
        RangeMap part = map_.slice(a, z);
        tried_.forEachIn(a, z, [&](i64 s, i64 e) { part.remove(s, e); });
        const RangeMap untried = part;
        tried_.add(a, z);
        PassResult r = rescue::copyPass(r_, w_, part, cfg_, hooks_);
        if (r == PassResult::Done && !part.empty()) r = rescue::trimPass(r_, w_, part, cfg_, hooks_);
        if (r == PassResult::Done && !part.empty()) r = rescue::scrapePass(r_, w_, part, cfg_, hooks_);
        if (r == PassResult::Done && !part.empty()) {
            // Verwaltungsdaten sind wichtig: noch einmal mit viel Geduld (z.B. langsam anlaufende Platte)
            DWORD old = r_.timeout();
            r_.setTimeout(std::max<DWORD>(old, 15000));
            r = rescue::scrapePass(r_, w_, part, cfg_, hooks_);
            r_.setTimeout(old);
        }
        RangeMap now = map_.slice(a, z);
        untried.forEachIn(a, z, [&](i64 s, i64 e) { now.remove(s, e); });
        part.forEachIn(a, z, [&](i64 s, i64 e) { now.add(s, e); });
        map_.assignRange(a, z, now);
        if (r != PassResult::Done) result = r;
    }
    void readImage(i64 off, std::uint8_t* b, std::size_t len) {
        if (h_ == INVALID_HANDLE_VALUE)
            h_ = CreateFileW(ToLongPath(image_).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, 0, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) return;
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFF);
        ov.OffsetHigh = static_cast<DWORD>(static_cast<std::uint64_t>(off) >> 32);
        DWORD n = 0;
        ReadFile(h_, b, static_cast<DWORD>(len), &n, &ov);  // hinter dem Dateiende bleibt es bei Nullen
    }

    WinReader& r_;
    rescue::Writer& w_;
    RangeMap& map_;
    const rescue::Config& cfg_;
    const rescue::Hooks& hooks_;
    std::wstring image_;
    i64 size_;
    HANDLE h_ = INVALID_HANDLE_VALUE;
    RangeMap tried_;  // schon versuchte Bereiche
};

class Runner {
public:
    Runner(const JobConfig& cfg, const JobCallbacks& cb) : cfg_(cfg), cb_(cb), live_(cfg.live) {
        rc_.minSkip = std::max<i64>(4, cfg.skipKB) * 1024;
        rc_.maxSkip = std::max<i64>(rc_.minSkip, i64(256) << 20);
        startTick_ = GetTickCount64();
        speedTick_ = startTick_;
    }

    void run();

private:
    struct Pending {
        FileTask task;
        RangeMap map;
    };

    Outcome processFile(FileTask& t, RangeMap& map, int phase);
    void walkTree(const std::wstring& srcRoot, const std::wstring& dstRoot);
    void handle(const FileTask& t, Outcome o, RangeMap& map, int phase);
    bool checkpoint();
    bool waitForDevice(const std::wstring& what);
    bool sourceAlive();
    void ui(bool force);
    void setStatus(const std::wstring& s) { status_ = s; ui(true); }
    bool stopped() const { return g_cancel || fatal_; }
    void writeReport();
    bool saveMap(const std::wstring& path, const RangeMap& map, i64 size);

    JobConfig cfg_;
    JobCallbacks cb_;
    rescue::Config rc_;
    std::wstring srcRoot_, dstRoot_;

    JobStats st_;
    std::wstring status_;
    ULONGLONG startTick_ = 0, lastUi_ = 0, speedTick_ = 0;
    i64 speedBase_ = 0;
    double speedBps_ = -1;  // geglättete Geschwindigkeit in Byte/s
    bool fatal_ = false;
    bool folderMode_ = false;
    std::shared_ptr<LiveState> live_;
    ULONGLONG lastPublish_ = 0;
    std::uint64_t rescanHandled_ = 0;
    void publish(const RangeMap& map, bool force);
    PassResult deviceCopy(rescue::Reader& r, rescue::Writer& w, RangeMap& map, i64 size, const rescue::Hooks& hooks,
                          const std::function<PassResult()>& rescan);
    void LogCatalog(const fsr::Catalog& c);
    void scanExistingImage(const std::wstring& image, i64 size);
    void scanFileSystems(WinReader& r, rescue::Writer& w, RangeMap& map, i64 size, const std::wstring& image,
                         const rescue::Hooks& hooks, PassResult& res);

    // aktuell bearbeitetes Ziel (für Blockkarte und Restzeit)
    const RangeMap* curMap_ = nullptr;
    RangeMap curBad_;
    i64 curSize_ = 0, curPos_ = 0;
    int curPhase_ = 0;
    bool curDevice_ = false;
    std::wstring curName_;
    void fillTargetStats();
    bool sawSkippedReparse_ = false;
    int skippedLogged_ = 0;

    std::vector<Pending> pending_;                              // nach Phase 1 beschädigt
    std::vector<FileTask> failedOpen_;                          // ließen sich nicht öffnen
    std::vector<std::pair<std::wstring, i64>> damagedFinal_;    // rel, fehlende Bytes
    std::vector<std::pair<std::wstring, std::wstring>> failedFinal_;
    std::vector<std::pair<std::wstring, std::wstring>> failedDirs_;
};

void Runner::ui(bool force) {
    ULONGLONG now = GetTickCount64();
    if (!force && now - lastUi_ < 250) return;
    lastUi_ = now;
    if (now - speedTick_ >= 1000) {
        double bps = (st_.savedBytes - speedBase_) / ((now - speedTick_) / 1000.0);
        speedBps_ = (speedBps_ < 0) ? bps : speedBps_ * 0.75 + bps * 0.25;  // glätten
        speedBase_ = st_.savedBytes;
        speedTick_ = now;
    }
    st_.speedMBs = std::max(0.0, speedBps_) / (1024.0 * 1024.0);
    st_.elapsedSec = (now - startTick_) / 1000;
    st_.status = status_;
    st_.folderMode = folderMode_;
    fillTargetStats();
    if (curMap_ && curDevice_) publish(*curMap_, force);
    if (cb_.stats) cb_.stats(st_);
}

void Runner::publish(const RangeMap& map, bool force) {
    if (!live_) return;
    ULONGLONG now = GetTickCount64();
    if (!force && now - lastPublish_ < 1000) return;
    lastPublish_ = now;
    std::lock_guard<std::mutex> lock(live_->mu);
    live_->missing = map;
    live_->bad = curBad_;
    ++live_->version;
}

void Runner::LogCatalog(const fsr::Catalog& c) {
    for (const auto& note : c.notes) Log(L"   " + Utf8ToWide(note));
    std::size_t perCat[fsr::CatCount] = {};
    std::size_t files = 0, deleted = 0;
    for (const auto& n : c.nodes) {
        if (n.isDir() || (n.flags & fsr::NodeDetached)) continue;
        ++files;
        ++perCat[n.category];
        if (n.flags & fsr::NodeDeleted) ++deleted;
    }
    Log(std::to_wstring(files) + L" Dateien gefunden (" + std::to_wstring(perCat[fsr::CatImage]) + L" Bilder, " +
        std::to_wstring(perCat[fsr::CatVideo]) + L" Videos, " + std::to_wstring(perCat[fsr::CatDocument]) + L" Dokumente, " +
        std::to_wstring(perCat[fsr::CatAudio]) + L" Musik), davon " + std::to_wstring(deleted) + L" gelöscht.");
}

void Runner::scanExistingImage(const std::wstring& image, i64 size) {
    Log(L"Im Ziel liegt bereits ein vollständiges Abbild dieses Datenträgers – die Dateiliste wird daraus gelesen, "
        L"der Datenträger selbst wird nicht erneut belastet.");
    {
        std::lock_guard<std::mutex> lock(live_->mu);
        live_->imagePath = image;
        live_->diskSize = size;
        live_->missing.clear();
        live_->bad.clear();
        live_->scanning = true;
    }
    status_ = L"Lese Dateiliste aus dem vorhandenen Abbild ...";
    ui(true);
    fsr::FileSource src;
    auto cat = std::make_shared<fsr::Catalog>();
    if (!src.open(image)) {
        Log(L"[FEHLER] Abbild kann nicht geöffnet werden: " + image);
    } else {
        src.setSize(size);
        fsr::ScanDisk(src, *cat, [&](const std::string&, std::size_t found) {
            status_ = L"Lese Dateiliste aus dem Abbild: " + std::to_wstring(found) + L" Dateien gefunden ...";
            ui(false);
            return !stopped();
        });
        LogCatalog(*cat);
    }
    {
        std::lock_guard<std::mutex> lock(live_->mu);
        live_->catalog = cat;
        live_->scanning = false;
        ++live_->version;
    }
    if (cb_.catalogReady) cb_.catalogReady();
}

void Runner::scanFileSystems(WinReader& r, rescue::Writer& w, RangeMap& map, i64 size, const std::wstring& image,
                             const rescue::Hooks& hooks, PassResult& res) {
    {
        std::lock_guard<std::mutex> lock(live_->mu);
        live_->imagePath = image;
        live_->diskSize = size;
        live_->scanning = true;
    }
    Log(L"Lese zuerst die Verwaltungsdaten (Ordner, Dateinamen, Lage der Dateien) ...");
    status_ = L"Phase 1 – Verwaltungsdaten lesen (Ordner und Dateinamen) ...";
    ui(true);
    LiveSource src(r, w, map, rc_, hooks, image, size);
    auto cat = std::make_shared<fsr::Catalog>();
    bool ok = fsr::ScanDisk(src, *cat, [&](const std::string&, std::size_t found) {
        status_ = L"Phase 1 – Verwaltungsdaten lesen: " + std::to_wstring(found) + L" Dateien gefunden ...";
        ui(false);
        return !stopped() && src.result == PassResult::Done;
    });
    res = src.result;
    {
        std::lock_guard<std::mutex> lock(live_->mu);
        live_->scanning = false;
    }
    if (!ok || res != PassResult::Done) {
        if (res == PassResult::Done) res = PassResult::Stopped;
        return;
    }
    LogCatalog(*cat);
    if (cfg_.exploreOnly)
        Log(L"Dateien jetzt ansehen, auswählen und kopieren – gelesen wird nur, was angefordert wird.");
    else
        Log(L"Die Dateiliste ist schon jetzt einsehbar („Dateiliste“). Die Sicherung läuft weiter.");
    {
        std::lock_guard<std::mutex> lock(live_->mu);
        live_->catalog = cat;
        ++live_->version;
    }
    publish(map, true);
    if (cb_.catalogReady) cb_.catalogReady();
}

PassResult Runner::deviceCopy(rescue::Reader& r, rescue::Writer& w, RangeMap& map, i64 size, const rescue::Hooks& hooks,
                              const std::function<PassResult()>& rescan) {
    rescue::CopyState cst;
    i64 cursor = 0;
    const i64 chunk = i64(64) << 20;
    const bool explore = cfg_.exploreOnly;
    std::wstring normalStatus = status_;
    if (explore) {
        normalStatus = L"Explorer-Modus – Dateien werden nur bei Bedarf vom Datenträger gelesen";
        status_ = normalStatus;
        ui(true);
    }
    while (!stopped()) {
        // 0) Dateisysteme neu einlesen, wenn die Oberfläche das verlangt (BitLocker entsperrt)
        if (live_ && rescan) {
            std::uint64_t want;
            {
                std::lock_guard<std::mutex> lock(live_->mu);
                want = live_->rescanSeq;
            }
            if (want > rescanHandled_) {
                rescanHandled_ = want;
                Log(L"Schlüssel eingegeben – lese die Dateisysteme neu ein ...");
                PassResult rr = rescan();
                {
                    std::lock_guard<std::mutex> lock(live_->mu);
                    live_->rescanDoneSeq = std::max(live_->rescanDoneSeq, want);
                    ++live_->version;
                }
                if (rr != PassResult::Done) return rr;
                status_ = normalStatus;
                ui(true);
            }
        }
        // 1) vom Benutzer angeforderte Dateien (Vorrang / Vorschau / Wiederherstellen)
        std::vector<std::pair<i64, i64>> prio;
        std::uint64_t seq = 0;
        if (live_) {
            std::lock_guard<std::mutex> lock(live_->mu);
            prio.swap(live_->priority);
            seq = live_->prioSeq;
        }
        if (!prio.empty()) {
            i64 total = 0;
            for (auto& p : prio) total += map.bytesIn(std::max<i64>(0, p.first), std::min(size, p.second));
            if (total > 0) {
                if (!explore || total > (i64(8) << 20))
                    Log(std::wstring(explore ? L"Lese ausgewählte Dateien (" : L"Vorrang: sichere zuerst die ausgewählten Dateien (") +
                        FormatBytes(total) + L") ...");
                status_ = std::wstring(explore ? L"Lese ausgewählte Dateien vom Datenträger (" : L"Phase 1 – Vorrang für ausgewählte Dateien (") +
                          FormatBytes(total) + L")";
                ui(true);
            }
            for (auto& p : prio) {
                i64 a = std::max<i64>(0, p.first), z = std::min(size, p.second);
                if (z <= a || map.bytesIn(a, z) == 0) continue;
                RangeMap part = map.slice(a, z);
                PassResult res = rescue::copyPass(r, w, part, rc_, hooks);
                if (res == PassResult::Done && !part.empty()) res = rescue::trimPass(r, w, part, rc_, hooks);
                if (res == PassResult::Done && !part.empty()) res = rescue::scrapePass(r, w, part, rc_, hooks);
                map.assignRange(a, z, part);
                if (res != PassResult::Done) return res;
            }
            publish(map, true);
            if (live_) {
                std::lock_guard<std::mutex> lock(live_->mu);
                live_->prioDoneSeq = std::max(live_->prioDoneSeq, seq);
                ++live_->version;
            }
            if (total > 0) {
                if (!explore) Log(L"Vorrang erledigt – weiter mit der normalen Reihenfolge.");
                status_ = normalStatus;
                ui(true);
            }
        }
        if (explore) {
            // Explorer-Modus: nichts weiter kopieren, auf Anforderungen warten
            if (!checkpoint()) break;
            Sleep(150);
            continue;
        }
        // 2) nächster Abschnitt in normaler Reihenfolge
        i64 first = -1;
        map.forEachIn(cursor, size, [&](i64 s, i64) {
            if (first < 0) first = s;
        });
        if (first < 0) break;
        i64 a = std::max(cursor, first), z = std::min(size, a + chunk);
        RangeMap part = map.slice(a, z);
        PassResult res = rescue::copyPass(r, w, part, rc_, hooks, &cst);
        map.assignRange(a, z, part);
        if (res != PassResult::Done) return res;
        cursor = std::max(z, cst.nextOffset);
    }
    return stopped() ? PassResult::Stopped : PassResult::Done;
}

void Runner::fillTargetStats() {
    st_.phase = curMap_ ? curPhase_ : 0;
    st_.deviceMode = curDevice_;
    st_.blocks.clear();
    if (!curMap_ || curSize_ <= 0) {
        st_.etaSec = -1;
        return;
    }
    st_.targetName = curName_;
    st_.targetSize = curSize_;
    i64 missing = curMap_->totalBytes();
    st_.targetDone = curSize_ - missing;
    st_.targetBad = curBad_.totalBytes();
    // Restzeit: noch nicht versuchte Bytes / Tempo (nur in Phase 1 sinnvoll schätzbar)
    i64 untried = std::max<i64>(0, missing - st_.targetBad);
    st_.etaSec = (curPhase_ == 1 && speedBps_ > 64 * 1024 && (curDevice_ || !folderMode_)) ? untried / speedBps_ : -1;

    // Blockkarte nur bei großen Zielen (sonst flackert sie bei jeder kleinen Datei)
    if (curSize_ < (i64(32) << 20)) return;
    const int cells = 1200;
    st_.blocks.resize(cells);
    for (int i = 0; i < cells; ++i) {
        i64 a = curSize_ * i / cells, b = curSize_ * (i + 1) / cells;
        if (b <= a) b = a + 1;
        i64 miss = curMap_->bytesIn(a, b);
        if (curBad_.bytesIn(a, b) > 0) st_.blocks[i] = BlockBad;
        else if (miss == 0) st_.blocks[i] = BlockOk;
        else if (miss < b - a) st_.blocks[i] = BlockPartial;
        else st_.blocks[i] = BlockPending;
    }
    int cur = static_cast<int>(std::min<i64>(cells - 1, curPos_ * cells / curSize_));
    if (curPos_ > 0 && curPos_ < curSize_ && st_.blocks[cur] != BlockBad) st_.blocks[cur] = BlockCurrent;
}

bool Runner::checkpoint() {
    if (g_paused && !g_cancel) {
        std::wstring old = status_;
        setStatus(L"[PAUSIERT] " + old);
        while (g_paused && !g_cancel) Sleep(100);
        setStatus(old);
    }
    ui(false);
    return !stopped();
}

bool Runner::sourceAlive() {
    if (IsDevicePath(srcRoot_)) {
        WinReader r(srcRoot_, true, cfg_.timeoutMs, 65536);
        return r.open();
    }
    DirEntry e;
    DWORD err;
    return GetEntryInfo(srcRoot_, e, err);
}

bool Runner::waitForDevice(const std::wstring& what) {
    Log(L"[!!!] Das Quell-Laufwerk antwortet nicht mehr (" + what + L").");
    Log(L"      Automatisch pausiert. Bitte Kabel/Strom prüfen, ggf. neu anstecken, dann 'Weiter' klicken.");
    g_paused = true;
    if (cb_.autoPaused) cb_.autoPaused(L"Quell-Laufwerk antwortet nicht – Verbindung prüfen, dann 'Weiter' klicken.");
    std::wstring old = status_;
    setStatus(L"[PAUSIERT – Laufwerk weg] " + old);
    while (g_paused && !g_cancel) Sleep(200);
    if (g_cancel) return false;
    Log(L"Fortsetzung – versuche erneut ...");
    setStatus(old);
    return true;
}

bool Runner::saveMap(const std::wstring& path, const RangeMap& map, i64 size) {
    bool ok = WriteTextFile(path, map.serialize(size), FILE_ATTRIBUTE_HIDDEN);
    if (!ok) Log(L"[WARNUNG] Fortschrittskarte konnte nicht gespeichert werden: " + path);
    return ok;
}

// Rettet eine einzelne Datei (oder ein ganzes Laufwerk als Image).
// phase 1: schnelles Kopieren, phase 2: defekte Stellen nacharbeiten.
Outcome Runner::processFile(FileTask& t, RangeMap& map, int phase) {
    const std::wstring mapPath = t.dst + kMapSuffix;
    const std::wstring shown = t.rel.empty() ? FileNameOf(t.src) : t.rel;

    while (true) {  // Wiederholung, falls das Laufwerk zwischendurch weg war
        if (stopped()) return Outcome::Stopped;

        std::unique_ptr<WinReader> reader;
        if (t.isDevice) {
            reader.reset(new WinReader(t.src, true, cfg_.timeoutMs, rc_.blockSize));
            if (!reader->open()) {
                DWORD err = reader->lastError();
                if (err == ERROR_ACCESS_DENIED) {
                    Log(L"[FEHLER] Kein Zugriff auf " + t.src + L" – Programm bitte als Administrator starten.");
                    fatal_ = true;
                    return Outcome::Fatal;
                }
                if (!waitForDevice(ErrorText(err))) return Outcome::Stopped;
                continue;
            }
            t.info.size = reader->deviceSize();
            // Aufwecken: eine schlafende Festplatte braucht bis zu ~10 s zum Anlaufen
            DWORD oldTimeout = reader->timeout();
            reader->setTimeout(30000);
            const std::uint8_t* wd = nullptr;
            std::uint32_t wg = 0;
            ReadStatus ws = reader->read(0, 4096, wd, wg);
            reader->setTimeout(oldTimeout);
            if (ws == ReadStatus::DeviceLost) {
                if (!waitForDevice(ErrorText(reader->lastError()))) return Outcome::Stopped;
                continue;
            }
            if (ws != ReadStatus::Ok && phase == 2 && !map.contains(0)) {
                // Sektor 0 war schon gelesen und geht jetzt nicht mehr -> Laufwerk getrennt/hängt
                Log(L"   -> Eine bereits gesicherte Stelle ist jetzt unlesbar – das Laufwerk wurde vermutlich getrennt.");
                if (!waitForDevice(ErrorText(reader->lastError()))) return Outcome::Stopped;
                continue;
            }
            if (ws != ReadStatus::Ok) Log(L"Hinweis: Der Anfang des Datenträgers (Sektor 0) ist nicht lesbar.");
        }
        const i64 size = t.info.size;

        bool keepExisting = false;
        if (phase == 1) {
            map.clear();
            if (FileExists(mapPath)) {
                std::string txt;
                i64 mapSize = -1;
                if (ReadTextFile(mapPath, txt) && RangeMap::parse(txt, mapSize, map) && mapSize == size) {
                    keepExisting = true;
                    Log(L"Setze frühere Rettung fort: " + shown + L" (noch " + FormatBytes(map.totalBytes()) + L" offen)");
                } else {
                    map.clear();
                    map.add(0, size);  // Karte unbrauchbar -> komplett neu
                }
            } else {
                DirEntry existing;
                DWORD e;
                if (GetEntryInfo(t.dst, existing, e) && !existing.isDir() && existing.size == size) {
                    if (skippedLogged_++ < 20) Log(L"[VORHANDEN] " + shown + L" ist bereits vollständig im Ziel.");
                    else if (skippedLogged_ == 21) Log(L"[VORHANDEN] ... (weitere vorhandene Dateien werden still übersprungen)");
                    return Outcome::Skipped;
                }
                map.add(0, size);
            }
        } else {
            keepExisting = true;
        }

        if (!t.isDevice) {
            reader.reset(new WinReader(t.src, false, cfg_.timeoutMs, rc_.blockSize));
            if (size > 0 && !reader->open()) {
                DWORD err = reader->lastError();
                if (IsDeviceLostError(err) && !sourceAlive()) {
                    if (!waitForDevice(ErrorText(err))) return Outcome::Stopped;
                    continue;
                }
                Log(L"[NICHT LESBAR] " + shown + L" – " +
                    (err == ERROR_OPERATION_ABORTED ? std::wstring(L"Laufwerk hing beim Öffnen (Verwaltungsdaten defekt)")
                                                    : ErrorText(err)));
                if (phase == 1) failedOpen_.push_back(t);
                failedFinal_.emplace_back(shown, ErrorText(err));
                return Outcome::Failed;
            }
        }

        WinWriter w;
        bool opened = w.open(t.dst, keepExisting);
        if (opened && t.isDevice && !w.makeSparse())
            Log(L"Hinweis: Das Ziel-Laufwerk kann keine Sparse-Dateien (z.B. FAT32/exFAT). Das Abbild belegt dort mehr Platz, "
                L"und Lücken müssen mit Nullen aufgefüllt werden – ein NTFS-Ziel ist schneller.");
        if (!opened) {
            DWORD err = w.lastError();
            Log(L"[FEHLER] Zieldatei kann nicht angelegt werden: " + t.dst + L" – " + ErrorText(err));
            if (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL) {
                Log(L"[ABBRUCH] Das Ziel-Laufwerk ist voll.");
                fatal_ = true;
                return Outcome::Fatal;
            }
            failedFinal_.emplace_back(shown, L"Ziel: " + ErrorText(err));
            return Outcome::Failed;
        }

        if (size == 0) {
            if (cfg_.keepTimestamps && !t.isDevice) w.setTimes(&t.info.created, &t.info.accessed, &t.info.written);
            w.close();
            return Outcome::Complete;
        }

        // ---- Hooks für den Kern
        i64 fileDone = size - map.totalBytes();
        int errorsLogged = 0;
        ULONGLONG lastMapSave = 0;
        bool mapDirty = false;
        auto maybeSaveMap = [&](bool force) {
            if (!mapDirty && !force) return;
            ULONGLONG now = GetTickCount64();
            if (force || lastMapSave == 0 || now - lastMapSave > 30000) {
                saveMap(mapPath, map, size);
                lastMapSave = now;
                mapDirty = false;
            }
        };
        rescue::Hooks hooks;
        int errorsInRow = 0;
        i64 lastGood = -1;
        bool probeLost = false;
        hooks.checkpoint = [&] { return checkpoint(); };
        hooks.progress = [&](i64 n, i64 off, i64 len) {
            errorsInRow = 0;
            lastGood = off;
            curPos_ = off + len;
            curBad_.remove(off, off + len);
            st_.savedBytes += n;
            fileDone += n;
            if (phase == 2) st_.missingBytes -= n;
            st_.filePermille = static_cast<int>(fileDone * 1000 / size);
            if (t.isDevice && GetTickCount64() - lastMapSave > 60000) mapDirty = true;  // Image regelmäßig sichern
            maybeSaveMap(false);
        };
        hooks.error = [&](ReadStatus s, i64 off, i64 len) {
            if (++errorsInRow >= 6) {
                // Mehrere Fehler hintereinander: ist das Laufwerk überhaupt noch da? Eine schon gesicherte Stelle prüfen.
                errorsInRow = 0;
                i64 probeAt = lastGood;
                if (probeAt < 0) {
                    // erste Stelle, die laut Karte bereits gesichert ist
                    i64 cand = 0;
                    for (const auto& r : map.list()) {
                        if (r.first > cand) break;
                        cand = r.second;
                    }
                    if (cand < size) probeAt = cand;
                }
                bool alive = true;
                if (probeAt >= 0) {
                    WinReader probe(t.src, t.isDevice, 5000, 65536);
                    const std::uint8_t* pd = nullptr;
                    std::uint32_t pg = 0;
                    alive = probe.open() && probe.read((probeAt / 4096) * 4096, 4096, pd, pg) == ReadStatus::Ok && pg > 0;
                }
                if (!alive) {
                    Log(L"   -> Auch eine vorher lesbare Stelle ist jetzt unlesbar – das Laufwerk wurde vermutlich getrennt.");
                    reader->markLost();
                    probeLost = true;
                }
            }
            curPos_ = off + len;
            curBad_.add(off, std::min(off + len, size));
            mapDirty = true;
            maybeSaveMap(false);
            if (errorsLogged < 8) {
                std::wstring what = (s == ReadStatus::Timeout) ? L"ZEITÜBERSCHREITUNG" : L"LESEFEHLER";
                Log(L"   -> " + what + L" bei " + FormatBytes(off) + L" (" + std::to_wstring(off) + L"), " +
                    FormatBytes(len) + (s == ReadStatus::Timeout ? L"" : L" – " + ErrorText(reader->lastError())));
            } else if (errorsLogged == 8) {
                Log(L"   -> weitere Fehler in dieser Datei werden nicht einzeln protokolliert ...");
            }
            ++errorsLogged;
        };

        st_.filePermille = static_cast<int>(fileDone * 1000 / size);
        // Ziel für Anzeige merken (wird beim Verlassen wieder gelöscht)
        struct TargetScope {
            Runner* r;
            ~TargetScope() {
                // Endstand eines großen Ziels noch einmal anzeigen, dann abmelden
                if (r->curSize_ >= (i64(32) << 20) || r->curDevice_ || !r->folderMode_) r->ui(true);
                r->curMap_ = nullptr;
            }
        } targetScope{this};
        curMap_ = &map;
        curSize_ = size;
        curPos_ = 0;
        curPhase_ = phase;
        curDevice_ = t.isDevice;
        curName_ = shown;
        curBad_.clear();
        if (phase == 2) curBad_ = map;  // alles Offene ist in Phase 1 bereits gescheitert
        if (phase == 1) {
            status_ = L"Phase 1 – Kopieren: " + shown + L" (" + FormatBytes(size) + L")";
            if (!keepExisting && size >= (i64(100) << 20)) Log(L"Kopiere " + shown + L" (" + FormatBytes(size) + L")");
        } else {
            status_ = L"Phase 2 – Nacharbeiten: " + shown + L" (" + FormatBytes(map.totalBytes()) + L" offen)";
            Log(L"Nacharbeit: " + shown + L" – " + FormatBytes(map.totalBytes()) + L" in " + std::to_wstring(map.count()) +
                L" Fehlerbereich(en)");
        }
        ui(true);

        PassResult res = PassResult::Done;
        if (phase == 1 && t.isDevice && live_) {
            if (!live_->catalog) scanFileSystems(*reader, w, map, size, t.dst, hooks, res);
            if (res == PassResult::Done) {
                status_ = L"Phase 1 – Kopieren: " + shown + L" (" + FormatBytes(size) + L")";
                ui(true);
                res = deviceCopy(*reader, w, map, size, hooks, [&] {
                    PassResult rr = PassResult::Done;
                    scanFileSystems(*reader, w, map, size, t.dst, hooks, rr);
                    return rr;
                });
            }
        } else if (phase == 1) {
            res = rescue::copyPass(*reader, w, map, rc_, hooks);
        } else {
            res = rescue::trimPass(*reader, w, map, rc_, hooks);
            for (int i = 0; i <= cfg_.retries && res == PassResult::Done && !map.empty(); ++i) {
                if (i > 0) Log(L"   Wiederholung " + std::to_wstring(i) + L": " + FormatBytes(map.totalBytes()) + L" offen");
                res = rescue::scrapePass(*reader, w, map, rc_, hooks);
            }
        }

        if (res == PassResult::DeviceLost) {
            saveMap(mapPath, map, size);
            w.close();
            reader.reset();
            if (sourceAlive() && !probeLost) {
                // Laufwerk ist noch da, aber der Treiber hängt -> kurz Luft lassen und weiter
                Log(L"   -> Laufwerk hängt, warte 5 Sekunden ...");
                Sleep(5000);
            } else if (!waitForDevice(L"beim Lesen von " + shown)) {
                return Outcome::Stopped;
            }
            continue;  // erneut versuchen (Phase 1 lädt die gespeicherte Karte)
        }
        if (res == PassResult::WriteFailed) {
            DWORD err = w.lastError();
            Log(L"[ABBRUCH] Schreiben ins Ziel fehlgeschlagen: " + ErrorText(err));
            saveMap(mapPath, map, size);
            fatal_ = true;
            return Outcome::Fatal;
        }
        if (res == PassResult::Stopped) {
            if (!map.empty()) saveMap(mapPath, map, size);
            return Outcome::Stopped;
        }

        // Fertig mit dieser Phase
        w.setSize(size);
        if (cfg_.keepTimestamps && !t.isDevice) w.setTimes(&t.info.created, &t.info.accessed, &t.info.written);
        w.close();
        if (map.empty()) {
            DeleteFileW(ToLongPath(mapPath).c_str());
            if (!t.isDevice) {
                DWORD keep = t.info.attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
                                                  FILE_ATTRIBUTE_ARCHIVE);
                if (keep) SetFileAttributesW(ToLongPath(t.dst).c_str(), keep);
            }
            return Outcome::Complete;
        }
        saveMap(mapPath, map, size);
        return Outcome::Damaged;
    }
}

void Runner::handle(const FileTask& t, Outcome o, RangeMap& map, int phase) {
    const std::wstring shown = t.rel.empty() ? FileNameOf(t.src) : t.rel;
    switch (o) {
    case Outcome::Complete:
        ++st_.okFiles;
        if (phase == 2) {
            --st_.damagedFiles;
            Log(L"[REPARIERT] " + shown + L" ist jetzt vollständig gerettet.");
        } else if (t.info.size >= (i64(100) << 20) || t.isDevice) {
            Log(L"[100% OK] " + shown);
        }
        break;
    case Outcome::Skipped:
        ++st_.okFiles;
        break;
    case Outcome::Damaged:
        if (phase == 1) {
            ++st_.damagedFiles;
            st_.missingBytes += map.totalBytes();
            Log(L"[BESCHÄDIGT] " + shown + L" – " + FormatBytes(map.totalBytes()) + L" vorerst unlesbar" +
                (cfg_.fineStep ? L" (wird in Phase 2 nachgearbeitet)" : L""));
            if (cfg_.fineStep) pending_.push_back(Pending{t, map});
            else damagedFinal_.emplace_back(shown, map.totalBytes());
        } else {
            Log(L"[TEIL-GERETTET] " + shown + L" – " + FormatBytes(map.totalBytes()) + L" endgültig unlesbar (mit Nullen gefüllt)");
            damagedFinal_.emplace_back(shown, map.totalBytes());
        }
        break;
    case Outcome::Failed:
        if (phase == 1) ++st_.failedFiles;
        break;
    case Outcome::Stopped:
    case Outcome::Fatal:
        break;
    }
    ui(false);
}

void Runner::walkTree(const std::wstring& srcRoot, const std::wstring& dstRoot) {
    struct Dir {
        std::wstring src, dst, rel;
    };
    std::vector<Dir> stack;
    stack.push_back({srcRoot, dstRoot, L""});

    while (!stack.empty() && !stopped()) {
        Dir d = stack.back();
        stack.pop_back();
        if (!checkpoint()) break;
        status_ = L"Phase 1 – Lese Ordner: " + (d.rel.empty() ? d.src : d.rel);
        ui(false);

        std::vector<DirEntry> entries;
        DWORD err = 0;
        bool ok = ListDirectory(d.src, entries, err);
        if (!ok) {
            if (IsDeviceLostError(err) && !sourceAlive()) {
                if (!waitForDevice(ErrorText(err))) break;
                stack.push_back(d);  // nochmal versuchen
                continue;
            }
            std::wstring name = d.rel.empty() ? d.src : d.rel;
            std::wstring why = (err == ERROR_OPERATION_ABORTED) ? L"Laufwerk hing (Verzeichnis defekt)" : ErrorText(err);
            Log(std::wstring(entries.empty() ? L"[ORDNER UNLESBAR] " : L"[ORDNER TEILWEISE LESBAR] ") + name + L" – " + why);
            failedDirs_.emplace_back(name, why);
        }
        if (!CreateDirs(d.dst)) {
            DWORD e = GetLastError();
            std::wstring name = d.rel.empty() ? d.src : d.rel;
            if (e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL || !IsDirectory(dstRoot_)) {
                Log(L"[ABBRUCH] Zielordner kann nicht angelegt werden: " + d.dst + L" – " + ErrorText(e));
                fatal_ = true;
                break;
            }
            Log(L"[FEHLER] Zielordner kann nicht angelegt werden, Ordner wird übersprungen: " + name + L" – " + ErrorText(e));
            failedDirs_.emplace_back(name, L"Ziel: " + ErrorText(e));
            continue;
        }

        std::vector<Dir> subdirs;
        for (auto& e : entries) {
            if (stopped()) break;
            std::wstring rel = d.rel.empty() ? e.name : d.rel + L"\\" + e.name;
            if (e.isDir()) {
                if (e.isReparse()) {
                    if (!sawSkippedReparse_) Log(L"Hinweis: Verknüpfungen/Junctions (z.B. 'Eigene Dateien') werden übersprungen.");
                    sawSkippedReparse_ = true;
                    continue;
                }
                if (d.rel.empty() && Lower(e.name) == L"system volume information") continue;
                subdirs.push_back({JoinPath(d.src, e.name), JoinPath(d.dst, e.name), rel});
                continue;
            }
            if (EndsWithI(e.name, kMapSuffix)) continue;
            FileTask t;
            t.src = JoinPath(d.src, e.name);
            t.dst = JoinPath(d.dst, e.name);
            t.rel = rel;
            t.info = e;
            RangeMap map;
            Outcome o = processFile(t, map, 1);
            handle(t, o, map, 1);
        }
        // in umgekehrter Reihenfolge auf den Stapel -> alphabetische Abarbeitung
        for (auto it = subdirs.rbegin(); it != subdirs.rend(); ++it) stack.push_back(*it);
    }
}

void Runner::writeReport() {
    std::wstring r;
    r += L"RETTUNGSBERICHT – " + TimeStamp(true) + L"\r\n";
    r += L"================================================================\r\n";
    r += L"Quelle: " + cfg_.src + L"\r\nZiel:   " + cfg_.dst + L"\r\n\r\n";
    r += L"Vollständig gerettet:   " + std::to_wstring(st_.okFiles) + L" Datei(en)\r\n";
    r += L"Teilweise gerettet:     " + std::to_wstring(damagedFinal_.size()) + L" Datei(en)\r\n";
    r += L"Nicht lesbar:           " + std::to_wstring(failedFinal_.size()) + L" Datei(en)\r\n";
    r += L"Unlesbare Ordner:       " + std::to_wstring(failedDirs_.size()) + L"\r\n";
    r += L"In diesem Lauf gelesen: " + FormatBytes(st_.savedBytes) + L"\r\n";
    if (g_cancel) r += L"\r\n!! Die Rettung wurde abgebrochen. Erneut starten setzt sie fort.\r\n";
    if (fatal_) r += L"\r\n!! Die Rettung wurde wegen eines Fehlers abgebrochen (siehe Protokoll).\r\n";

    if (!damagedFinal_.empty()) {
        r += L"\r\nTEILWEISE GERETTETE DATEIEN (unlesbare Stellen sind mit Nullen gefüllt):\r\n";
        for (auto& d : damagedFinal_) r += L"  " + d.first + L"   [fehlt: " + FormatBytes(d.second) + L"]\r\n";
        r += L"  -> Bilder/Videos/Dokumente lassen sich oft trotzdem öffnen oder mit Reparaturprogrammen retten.\r\n";
        r += L"  -> Ein erneuter Start versucht nur noch die fehlenden Stellen (Datei *.rettung-map daneben).\r\n";
    }
    if (!failedFinal_.empty()) {
        r += L"\r\nNICHT LESBARE DATEIEN:\r\n";
        for (auto& f : failedFinal_) r += L"  " + f.first + L"   (" + f.second + L")\r\n";
    }
    if (!failedDirs_.empty()) {
        r += L"\r\nNICHT (VOLLSTÄNDIG) LESBARE ORDNER:\r\n";
        for (auto& f : failedDirs_) r += L"  " + f.first + L"   (" + f.second + L")\r\n";
        r += L"  -> Tipp: Ganze Festplatte als Image sichern ('Laufwerk...') und das Image mit\r\n"
             L"     einem Programm wie TestDisk/PhotoRec oder R-Studio auswerten.\r\n";
    }
    std::wstring path = JoinPath(dstRoot_, L"Rettungsbericht.txt");
    if (WriteTextFile(path, "\xEF\xBB\xBF" + ToUtf8(r), FILE_ATTRIBUTE_NORMAL)) Log(L"Bericht gespeichert: " + path);
}

void Runner::run() {
    srcRoot_ = cfg_.src;
    bool isDevice = IsDevicePath(cfg_.src) || cfg_.treatAsDevice;
    bool srcIsDir = false;
    if (!isDevice) {
        while (srcRoot_.size() > 3 && (srcRoot_.back() == L'\\' || srcRoot_.back() == L'/')) srcRoot_.pop_back();
        if (srcRoot_.size() == 2 && srcRoot_[1] == L':') srcRoot_ += L"\\";  // "E:" -> "E:\"
        srcIsDir = IsDirectory(srcRoot_);
    }

    // Ziel bestimmen
    std::wstring dstFile;
    if (isDevice || !srcIsDir) {
        bool dstIsDir = IsDirectory(cfg_.dst);
        std::wstring ext = FileNameOf(cfg_.dst);
        bool looksLikeFile = !dstIsDir && ext.find(L'.') != std::wstring::npos;
        if (looksLikeFile) {
            dstFile = cfg_.dst;
            dstRoot_ = ParentPath(cfg_.dst);
        } else {
            dstRoot_ = cfg_.dst;
            std::wstring name;
            if (isDevice) {
                std::wstring dev = IsDevicePath(cfg_.src) ? cfg_.src.substr(4) : FileNameOf(cfg_.src);  // hinter "\\.\"
                // Endung .dd statt .img: Windows hält .img beim Doppelklick für ein CD-Abbild und meldet "beschädigt".
                // Ein schon vorhandenes .img (frühere Version) wird weiterverwendet.
                std::wstring base = (dev.size() == 2 && dev[1] == L':') ? std::wstring(L"Partition_") + dev[0] : dev;
                if (!IsDevicePath(cfg_.src)) name = dev;
                else if (FileExists(JoinPath(dstRoot_, base + L".img"))) name = base + L".img";
                else name = base + L".dd";
            } else {
                name = FileNameOf(srcRoot_);
            }
            dstFile = JoinPath(dstRoot_, name);
        }
    } else {
        dstRoot_ = cfg_.dst;
    }
    if (!CreateDirs(dstRoot_)) {
        if (cb_.log) cb_.log(L"[FEHLER] Zielordner kann nicht angelegt werden: " + dstRoot_ + L" – " + ErrorText(GetLastError()));
        status_ = L"Zielordner kann nicht angelegt werden.";
        ui(true);
        return;
    }
    OpenLogFile(JoinPath(dstRoot_, L"rettungs_protokoll.txt"));

    Log(L"================================================================");
    Log(L"Datenrettung gestartet: " + cfg_.src + L"  ->  " + cfg_.dst);
    Log(L"Timeout " + std::to_wstring(cfg_.timeoutMs) + L" ms | Sprung " + std::to_wstring(cfg_.skipKB) +
        L" KB | Nacharbeit " + (cfg_.fineStep ? L"AN" : L"AUS") + L" | Wiederholungen " + std::to_wstring(cfg_.retries));
    if (!EnableBackupPrivilege())
        Log(L"Hinweis: Ohne Administratorrechte können geschützte Ordner (z.B. andere Benutzerprofile) evtl. nicht gelesen werden.");

    if (isDevice) {
        Log(L"Hinweis: Die Abbild-Datei nicht per Doppelklick öffnen (Windows hält sie für eine CD und meldet "
            L"„beschädigt“). Zum Ansehen: „Abbild öffnen …“ in diesem Programm.");
        if (!cfg_.exploreOnly) {
            // Anleitung, wie man das Abbild auf einem Mac öffnet (z.B. bei Mac-Festplatten)
            std::wstring img = dstFile.substr(dstFile.find_last_of(L"\\/") + 1);
            std::string t =
                "\xEF\xBB\xBF"
                "Das Abbild \"" + WideToUtf8(img) + "\" enthaelt die ganze Festplatte Sektor fuer Sektor (Rohabbild).\r\n"
                "Es laesst sich auf einem Mac wie eine angeschlossene Festplatte oeffnen - nur lesend, das Abbild bleibt unveraendert.\r\n\r\n"
                "So geht es:\r\n"
                "1. Die Festplatte mit dem Abbild an den Mac anschliessen (eine Windows-/NTFS-Platte kann macOS lesen, das genuegt).\r\n"
                "2. Programm \"Terminal\" oeffnen (Programme > Dienstprogramme > Terminal).\r\n"
                "3. Folgendes eintippen, danach EIN Leerzeichen:\r\n\r\n"
                "   hdiutil attach -readonly -imagekey diskimage-class=CRawDiskImage\r\n\r\n"
                "4. Die Abbild-Datei aus dem Finder in das Terminal-Fenster ziehen (der Pfad wird eingefuegt) und Enter druecken.\r\n"
                "5. Die Partitionen erscheinen im Finder links unter \"Orte\". Ist das Mac-Laufwerk mit FileVault\r\n"
                "   verschluesselt, fragt macOS nach dem Kennwort.\r\n\r\n"
                "Zum Schluss im Finder auf das Auswerfen-Symbol klicken.\r\n\r\n"
                "Alternative ohne Terminal: Die Datei in \"...dmg\" umbenennen und doppelklicken (klappt bei den meisten\r\n"
                "macOS-Versionen). Vorher die Sicherung in diesem Programm beenden; fuer \"Abbild oeffnen\" hier\r\n"
                "spaeter einfach wieder zurueck umbenennen.\r\n";
            WriteTextFile(JoinPath(dstRoot_, L"Abbild auf dem Mac öffnen.txt"), t, FILE_ATTRIBUTE_NORMAL);
        }
        if (cfg_.exploreOnly) {
            Log(L"Modus: Laufwerk durchsuchen (Explorer). Zwischenspeicher: " + dstFile);
            Log(L"Es werden nur die Verwaltungsdaten und die ausgewählten Dateien gelesen – nicht der ganze Datenträger.");
        } else {
            Log(L"Modus: ganzes Laufwerk als Image -> " + dstFile);
        }
        Log(L"Ablauf: 1. Verwaltungsdaten lesen -> Dateiliste erscheint  2. alles kopieren  3. defekte Stellen nacharbeiten.");
        Log(L"        Dateien können jederzeit unter „Gefundene Dateien“ angesehen, vorgezogen und wiederhergestellt werden.");
        FileTask t;
        t.src = cfg_.src;
        t.dst = dstFile;
        t.isDevice = true;
        RangeMap map;
        Outcome o = processFile(t, map, 1);
        if (o == Outcome::Skipped && live_) scanExistingImage(t.dst, t.info.size);
        handle(t, o, map, 1);
    } else if (srcIsDir) {
        Log(L"Modus: Ordner/Laufwerk dateiweise retten");
        folderMode_ = true;
        walkTree(srcRoot_, dstRoot_);
    } else {
        DirEntry info;
        DWORD err = 0;
        if (!GetEntryInfo(srcRoot_, info, err)) {
            Log(L"[FEHLER] Quelle nicht gefunden oder Laufwerk antwortet nicht: " + cfg_.src + L" – " + ErrorText(err));
            fatal_ = true;
        } else {
            FileTask t;
            t.src = srcRoot_;
            t.dst = dstFile;
            t.info = info;
            RangeMap map;
            Outcome o = processFile(t, map, 1);
            handle(t, o, map, 1);
        }
    }

    // ---- Phase 2: defekte Stellen nacharbeiten
    if (!stopped() && (!pending_.empty() || !failedOpen_.empty())) {
        Log(L"----------------------------------------------------------------");
        Log(L"Phase 1 fertig. Phase 2: " + std::to_wstring(pending_.size()) + L" beschädigte Datei(en) nacharbeiten" +
            (failedOpen_.empty() ? L"" : L", " + std::to_wstring(failedOpen_.size()) + L" unlesbare erneut versuchen"));
        if (!failedOpen_.empty()) {
            std::vector<FileTask> retry;
            retry.swap(failedOpen_);
            for (auto& t : retry) {
                if (stopped()) break;
                const std::wstring shown = t.rel.empty() ? FileNameOf(t.src) : t.rel;
                // aus der Fehlerliste nehmen; schlägt es wieder fehl, wird neu eingetragen
                failedFinal_.erase(std::remove_if(failedFinal_.begin(), failedFinal_.end(),
                                                  [&](const std::pair<std::wstring, std::wstring>& f) { return f.first == shown; }),
                                   failedFinal_.end());
                RangeMap map;
                Outcome o = processFile(t, map, 1);
                if (o == Outcome::Stopped || o == Outcome::Fatal) break;
                if (o == Outcome::Failed) continue;  // bleibt gezählt und gelistet
                --st_.failedFiles;
                Log(L"[ZWEITER VERSUCH OK] " + shown);
                handle(t, o, map, 1);
            }
            failedOpen_.clear();
        }
        for (size_t i = 0; i < pending_.size() && !stopped(); ++i) {
            Outcome o = processFile(pending_[i].task, pending_[i].map, 2);
            if (o == Outcome::Stopped || o == Outcome::Fatal) break;
            handle(pending_[i].task, o, pending_[i].map, 2);
        }
    }
    if (stopped()) {
        // Was nicht mehr nachgearbeitet wurde, steht trotzdem im Bericht
        for (auto& p : pending_) {
            const std::wstring shown = p.task.rel.empty() ? FileNameOf(p.task.src) : p.task.rel;
            bool listed = std::any_of(damagedFinal_.begin(), damagedFinal_.end(),
                                      [&](const std::pair<std::wstring, i64>& d) { return d.first == shown; });
            if (!listed && !p.map.empty()) damagedFinal_.emplace_back(shown, p.map.totalBytes());
        }
    }

    st_.filePermille = stopped() ? st_.filePermille : 1000;
    st_.finished = true;
    Log(L"================================================================");
    std::wstring summary = L"Vollständig: " + std::to_wstring(st_.okFiles) + L" | Teilweise: " +
                           std::to_wstring(damagedFinal_.size()) + L" | Nicht lesbar: " + std::to_wstring(failedFinal_.size()) +
                           L" | Gelesen: " + FormatBytes(st_.savedBytes);
    if (g_cancel) {
        Log(L"Abgebrochen. Ein erneuter Start mit gleichen Pfaden setzt die Rettung fort.");
        status_ = L"Abgebrochen – erneut starten setzt fort. " + summary;
    } else if (fatal_) {
        status_ = L"Wegen eines Fehlers beendet – siehe Protokoll.";
    } else {
        Log(L"Fertig!");
        status_ = L"Fertig! " + summary;
    }
    Log(summary);
    if (live_) {
        std::lock_guard<std::mutex> lock(live_->mu);
        live_->finished = true;
        live_->complete = !stopped();
        ++live_->version;
    }
    if (cfg_.exploreOnly) {
        status_ = L"Explorer beendet. Bereits gelesene Daten bleiben im Zwischenspeicher (Abbild) erhalten.";
        Log(L"Explorer-Modus beendet.");
        ui(true);
        return;
    }
    writeReport();
    ui(true);
}

}  // namespace

void Run(const JobConfig& cfg, const JobCallbacks& cb) {
    g_logUi = cb.log;
    // Standby verhindern, solange gerettet wird
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    g_syncTimeoutMs = std::max<DWORD>(15000, cfg.timeoutMs * 5);
    g_watchdog.start(GetCurrentThreadId());
    {
        Runner r(cfg, cb);
        r.run();
    }
    g_watchdog.stop();
    SetThreadExecutionState(ES_CONTINUOUS);
    CloseLogFile();
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logUi = nullptr;
}

}  // namespace job

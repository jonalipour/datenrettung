#include "win_io.h"

#include <winioctl.h>

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <cwctype>
#include <mutex>

namespace winio {

using rescue::i64;
using rescue::ReadStatus;

Watchdog g_watchdog;
DWORD g_syncTimeoutMs = 15000;

// ================================================================ Pfade

bool IsDevicePath(const std::wstring& p) {
    return p.rfind(L"\\\\.\\", 0) == 0;
}

std::wstring ToLongPath(const std::wstring& in) {
    if (in.empty() || IsDevicePath(in) || in.rfind(L"\\\\?\\", 0) == 0) return in;
    std::wstring p = in;
    std::replace(p.begin(), p.end(), L'/', L'\\');
    DWORD n = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (n > 0) {
        std::wstring full(n, L'\0');
        DWORD m = GetFullPathNameW(p.c_str(), n, &full[0], nullptr);
        if (m > 0 && m < n) {
            full.resize(m);
            p = full;
        }
    }
    if (p.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

std::wstring JoinPath(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

std::wstring ParentPath(const std::wstring& p) {
    std::wstring s = p;
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    size_t pos = s.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return L"";
    if (pos == 2 && s.size() > 1 && s[1] == L':') return s.substr(0, 3);  // "C:\"
    return s.substr(0, pos);
}

std::wstring FileNameOf(const std::wstring& p) {
    std::wstring s = p;
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    size_t pos = s.find_last_of(L"\\/");
    return pos == std::wstring::npos ? s : s.substr(pos + 1);
}

std::wstring VolumeOf(const std::wstring& p) {
    wchar_t buf[MAX_PATH + 1] = {};
    if (IsDevicePath(p)) return L"";
    if (!GetVolumePathNameW(p.c_str(), buf, MAX_PATH)) return L"";
    std::wstring v = buf;
    std::transform(v.begin(), v.end(), v.begin(), ::towupper);
    return v;
}

std::wstring ErrorText(DWORD err) {
    wchar_t* msg = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, err, 0, reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    std::wstring s;
    if (n && msg) {
        s.assign(msg, n);
        while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ' || s.back() == L'.')) s.pop_back();
    }
    if (msg) LocalFree(msg);
    return L"Code " + std::to_wstring(err) + (s.empty() ? L"" : L": " + s);
}

bool IsDeviceLostError(DWORD err) {
    switch (err) {
    case ERROR_NOT_READY:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_NO_SUCH_DEVICE:
    case ERROR_DEVICE_REMOVED:
    case ERROR_BAD_UNIT:
    case ERROR_FILE_INVALID:       // Datenträger wurde entfernt/neu eingebunden
    case ERROR_NETNAME_DELETED:
    case ERROR_BAD_NETPATH:
    case ERROR_INVALID_HANDLE:
        return true;
    default:
        return false;
    }
}

// ================================================================ Wachhund

void Watchdog::start(DWORD workerThreadId) {
    stop();
    thread_ = OpenThread(THREAD_TERMINATE, FALSE, workerThreadId);  // für CancelSynchronousIo nötig
    running_ = true;
    th_ = std::thread(&Watchdog::loop, this);
}

void Watchdog::stop() {
    running_ = false;
    if (th_.joinable()) th_.join();
    if (thread_) CloseHandle(thread_);
    thread_ = nullptr;
}

void Watchdog::arm(DWORD ms) { deadline_ = GetTickCount64() + ms; }
void Watchdog::disarm() { deadline_ = 0; }

void Watchdog::loop() {
    while (running_) {
        Sleep(50);
        ULONGLONG d = deadline_.load();
        if (d != 0 && GetTickCount64() > d) {
            if (thread_) CancelSynchronousIo(thread_);
            ++fired_;
            deadline_ = GetTickCount64() + 1000;  // falls nötig erneut versuchen
        }
    }
}

// ================================================================ Lesen

struct WinReader::Request {
    OVERLAPPED ov{};
    HANDLE event = nullptr;
    HANDLE file = INVALID_HANDLE_VALUE;  // gehört dem Request, sobald er aufgegeben wurde
    std::uint8_t* buf = nullptr;
};

namespace {

std::mutex g_abandonedMutex;
std::vector<void*> g_abandoned;  // WinReader::Request*, deren Lesebefehl im Treiber hängt
constexpr size_t kMaxAbandoned = 32;

}  // namespace

// ---------------------------------------------------------------- Testhilfe: Fehler vortäuschen
// Nur für automatische Tests. Umgebungsvariable DATENRETTUNG_TESTFEHLER, z.B.
//   "bad:1048576-1052672,hang:5000000-5100000,flaky:9000000-9004096:2,deadafter:50000000,lostafter:80000000"
// bad = Lesefehler, hang = Zeitüberschreitung, flaky = erst nach n Fehlversuchen lesbar,
// deadafter = ab n gelesenen Bytes scheitert jeder Zugriff, lostafter = ab n Bytes ist das Laufwerk weg.
namespace {
struct Fault {
    char kind;
    i64 a, b;
    int n;
};
struct FaultConfig {
    std::vector<Fault> faults;
    i64 deadAfter = -1, lostAfter = -1;
    bool active = false;
};
std::mutex g_faultMutex;
std::vector<std::pair<std::pair<i64, i64>, int>> g_flakyLeft;
std::atomic<long long> g_faultBytes{0};

const FaultConfig& Faults() {
    static FaultConfig cfg = [] {
        FaultConfig c;
        wchar_t buf[4096] = {};
        if (!GetEnvironmentVariableW(L"DATENRETTUNG_TESTFEHLER", buf, 4096)) return c;
        std::wstring spec = buf;
        size_t pos = 0;
        while (pos <= spec.size()) {
            size_t comma = spec.find(L',', pos);
            std::wstring item = spec.substr(pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos);
            pos = comma == std::wstring::npos ? spec.size() + 1 : comma + 1;
            size_t colon = item.find(L':');
            if (colon == std::wstring::npos) continue;
            std::wstring kind = item.substr(0, colon), rest = item.substr(colon + 1);
            if (kind == L"deadafter") c.deadAfter = _wtoi64(rest.c_str());
            else if (kind == L"lostafter") c.lostAfter = _wtoi64(rest.c_str());
            else {
                size_t dash = rest.find(L'-'), c2 = rest.find(L':');
                if (dash == std::wstring::npos) continue;
                Fault f{static_cast<char>(kind[0]), _wtoi64(rest.substr(0, dash).c_str()),
                        _wtoi64(rest.substr(dash + 1, c2 == std::wstring::npos ? std::wstring::npos : c2 - dash - 1).c_str()),
                        c2 == std::wstring::npos ? 0 : _wtoi(rest.substr(c2 + 1).c_str())};
                c.faults.push_back(f);
                if (f.kind == 'f') g_flakyLeft.push_back({{f.a, f.b}, f.n});
            }
        }
        c.active = !c.faults.empty() || c.deadAfter >= 0 || c.lostAfter >= 0;
        return c;
    }();
    return cfg;
}
}  // namespace

// 0 = kein Fehler, sonst vorzutäuschendes Ergebnis
static int InjectFault(i64 off, i64 len, DWORD timeoutMs, DWORD& err) {
    const FaultConfig& c = Faults();
    if (!c.active) return 0;
    long long done = g_faultBytes.load();
    if (c.lostAfter >= 0 && done >= c.lostAfter) {
        err = ERROR_DEVICE_NOT_CONNECTED;
        return 3;
    }
    if (c.deadAfter >= 0 && done >= c.deadAfter) {
        err = ERROR_IO_DEVICE;
        return 1;
    }
    for (const Fault& f : c.faults) {
        if (off >= f.b || off + len <= f.a) continue;
        if (f.kind == 'b') {
            err = ERROR_CRC;
            return 1;
        }
        if (f.kind == 'h') {
            Sleep(std::min<DWORD>(timeoutMs, 1500));
            err = ERROR_SEM_TIMEOUT;
            return 2;
        }
        if (f.kind == 'f') {
            std::lock_guard<std::mutex> lock(g_faultMutex);
            for (auto& fl : g_flakyLeft)
                if (fl.first.first == f.a && fl.first.second == f.b && fl.second > 0) {
                    --fl.second;
                    err = ERROR_CRC;
                    return 1;
                }
        }
    }
    return 0;
}

int AbandonedRequestCount() {
    std::lock_guard<std::mutex> lock(g_abandonedMutex);
    return static_cast<int>(g_abandoned.size());
}

// Gibt aufgegebene Requests frei, deren Lesebefehl inzwischen doch fertig wurde.
static void ReapAbandoned() {
    std::lock_guard<std::mutex> lock(g_abandonedMutex);
    for (auto it = g_abandoned.begin(); it != g_abandoned.end();) {
        auto* r = static_cast<WinReader::Request*>(*it);
        if (WaitForSingleObject(r->event, 0) == WAIT_OBJECT_0) {
            CloseHandle(r->file);
            CloseHandle(r->event);
            VirtualFree(r->buf, 0, MEM_RELEASE);
            delete r;
            it = g_abandoned.erase(it);
        } else {
            ++it;
        }
    }
}

WinReader::WinReader(std::wstring path, bool isDevice, DWORD timeoutMs, std::uint32_t maxBlock)
    : path_(std::move(path)), isDevice_(isDevice), timeoutMs_(timeoutMs), cap_(std::max<std::uint32_t>(maxBlock, 65536)) {}

WinReader::~WinReader() {
    if (req_) {
        CloseHandle(req_->event);
        VirtualFree(req_->buf, 0, MEM_RELEASE);
        delete req_;
    }
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
}

bool WinReader::open() {
    {
        DWORD ferr = 0;
        const FaultConfig& c = Faults();
        if (c.active && c.lostAfter >= 0 && g_faultBytes.load() >= c.lostAfter) {
            (void)ferr;
            lastErr_ = ERROR_DEVICE_NOT_CONNECTED;
            return false;
        }
    }
    if (!reopen()) return false;
    if (isDevice_) {
        DWORD ret = 0;
        GET_LENGTH_INFORMATION li{};
        {
            WatchScope ws;
            if (DeviceIoControl(h_, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &li, sizeof(li), &ret, nullptr))
                devSize_ = li.Length.QuadPart;
        }
        DISK_GEOMETRY_EX geo{};
        {
            WatchScope ws;
            if (DeviceIoControl(h_, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0, &geo, sizeof(geo), &ret, nullptr)) {
                if (devSize_ == 0) devSize_ = geo.DiskSize.QuadPart;
                DWORD bps = geo.Geometry.BytesPerSector;
                if (bps >= 512 && bps <= 65536 && (bps & (bps - 1)) == 0) align_ = bps;
            }
        }
        if (devSize_ <= 0) {  // normale Datei (z.B. ein Abbild) wie ein Laufwerk behandeln
            LARGE_INTEGER fs{};
            if (GetFileSizeEx(h_, &fs)) devSize_ = fs.QuadPart;
        }
        if (devSize_ <= 0) {
            lastErr_ = GetLastError() ? GetLastError() : ERROR_INVALID_PARAMETER;
            return false;
        }
        if (align_ > 4096) align_ = 4096 * (align_ / 4096);
    }
    return true;
}

bool WinReader::reopen() {
    if (h_ != INVALID_HANDLE_VALUE) {
        CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
    std::wstring p = ToLongPath(path_);
    DWORD flags = FILE_FLAG_OVERLAPPED | FILE_FLAG_BACKUP_SEMANTICS;
    if (!buffered_) flags |= FILE_FLAG_NO_BUFFERING;
    else flags |= FILE_FLAG_RANDOM_ACCESS;  // kein Vorauslesen in defekte Bereiche
    for (int attempt = 0; attempt < 2; ++attempt) {
        {
            WatchScope ws;
            h_ = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, flags, nullptr);
        }
        if (h_ != INVALID_HANDLE_VALUE) return true;
        lastErr_ = GetLastError();
        if (!buffered_ && !isDevice_ && lastErr_ == ERROR_INVALID_PARAMETER) {
            buffered_ = true;  // z.B. Netzlaufwerk ohne ungepufferten Zugriff
            flags = FILE_FLAG_OVERLAPPED | FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_RANDOM_ACCESS;
            continue;
        }
        break;
    }
    return false;
}

ReadStatus WinReader::classify(DWORD err) {
    lastErr_ = err;
    if (IsDeviceLostError(err)) {
        // Prüfen, ob das Laufwerk wirklich weg ist oder nur kurz gestolpert ist
        if (!reopen()) return ReadStatus::DeviceLost;
    }
    return ReadStatus::BadData;
}

ReadStatus WinReader::read(i64 offset, std::uint32_t len, const std::uint8_t*& data, std::uint32_t& got) {
    got = 0;
    data = nullptr;
    ReapAbandoned();
    if (lost_) {
        lost_ = false;
        lastErr_ = ERROR_DEVICE_NOT_CONNECTED;
        return ReadStatus::DeviceLost;
    }
    {
        DWORD ferr = 0;
        int f = InjectFault(offset, len, timeoutMs_, ferr);
        if (f) {
            lastErr_ = ferr;
            return f == 1 ? ReadStatus::BadData : f == 2 ? ReadStatus::Timeout : ReadStatus::DeviceLost;
        }
    }

    if (AbandonedRequestCount() >= static_cast<int>(kMaxAbandoned)) {
        lastErr_ = ERROR_SEM_TIMEOUT;
        return ReadStatus::DeviceLost;  // Treiber hängt komplett
    }
    if (h_ == INVALID_HANDLE_VALUE && !reopen()) return ReadStatus::DeviceLost;

    // Länge auf Sektorgröße aufrunden (bei Dateien liefert Windows am Ende einfach weniger)
    std::uint32_t req = std::min(cap_, ((len + align_ - 1) / align_) * align_);

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!req_) {
            req_ = new Request();
            req_->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            req_->buf = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, cap_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!req_->event || !req_->buf) {
                lastErr_ = ERROR_NOT_ENOUGH_MEMORY;
                return ReadStatus::BadData;
            }
        }
        ZeroMemory(&req_->ov, sizeof(req_->ov));
        req_->ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFF);
        req_->ov.OffsetHigh = static_cast<DWORD>(static_cast<std::uint64_t>(offset) >> 32);
        req_->ov.hEvent = req_->event;
        ResetEvent(req_->event);

        BOOL ok = ReadFile(h_, req_->buf, req, nullptr, &req_->ov);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && err != ERROR_IO_PENDING) {
            if (err == ERROR_HANDLE_EOF) return ReadStatus::Ok;
            if (!buffered_ && !isDevice_ &&
                (err == ERROR_INVALID_PARAMETER || err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED)) {
                buffered_ = true;  // Dateisystem kann kein ungepuffertes Lesen
                if (reopen()) continue;
                return ReadStatus::DeviceLost;
            }
            return classify(err);
        }

        DWORD wait = WaitForSingleObject(req_->event, timeoutMs_);
        if (wait != WAIT_OBJECT_0) {
            // Timeout: Lesebefehl im Kernel abbrechen
            CancelIoEx(h_, &req_->ov);
            if (WaitForSingleObject(req_->event, 3000) != WAIT_OBJECT_0) {
                // Treiber hängt: Puffer + Handle aufgeben (später freigeben), neu öffnen
                req_->file = h_;
                {
                    std::lock_guard<std::mutex> lock(g_abandonedMutex);
                    g_abandoned.push_back(req_);
                }
                req_ = nullptr;
                h_ = INVALID_HANDLE_VALUE;
                lastErr_ = ERROR_SEM_TIMEOUT;
                if (!reopen()) return ReadStatus::DeviceLost;
                return ReadStatus::Timeout;
            }
            lastErr_ = ERROR_SEM_TIMEOUT;
            return ReadStatus::Timeout;  // abgebrochen, Ergebnis wird verworfen
        }

        DWORD n = 0;
        if (GetOverlappedResult(h_, &req_->ov, &n, FALSE)) {
            got = std::min<std::uint32_t>(n, len);
            g_faultBytes += got;
            data = req_->buf;
            return ReadStatus::Ok;
        }
        err = GetLastError();
        if (err == ERROR_HANDLE_EOF) {
            data = req_->buf;
            return ReadStatus::Ok;
        }
        if (!buffered_ && !isDevice_ &&
            (err == ERROR_INVALID_PARAMETER || err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED)) {
            buffered_ = true;
            if (reopen()) continue;
            return ReadStatus::DeviceLost;
        }
        if (err == ERROR_OPERATION_ABORTED) {
            lastErr_ = err;
            return ReadStatus::Timeout;
        }
        return classify(err);
    }
    return ReadStatus::BadData;
}

// ================================================================ Schreiben

bool WinWriter::open(const std::wstring& path, bool keepExisting) {
    close();
    std::wstring p = ToLongPath(path);
    // Schreibschutz/versteckt-Attribute würden das Überschreiben verhindern
    DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
    h_ = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, keepExisting ? OPEN_ALWAYS : CREATE_ALWAYS,
                     FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) {
        lastErr_ = GetLastError();
        return false;
    }
    return true;
}

bool WinWriter::write(i64 offset, const void* data, std::uint32_t len) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    while (len > 0) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFF);
        ov.OffsetHigh = static_cast<DWORD>(static_cast<std::uint64_t>(offset) >> 32);
        DWORD n = 0;
        if (!WriteFile(h_, p, len, &n, &ov) || n == 0) {
            lastErr_ = GetLastError();
            if (lastErr_ == ERROR_SUCCESS) lastErr_ = ERROR_WRITE_FAULT;
            return false;
        }
        p += n;
        offset += n;
        len -= n;
    }
    return true;
}

bool WinWriter::makeSparse() {
    DWORD ret = 0;
    return DeviceIoControl(h_, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr) != FALSE;
}

bool WinWriter::setSize(i64 size) {
    FILE_END_OF_FILE_INFO info{};
    info.EndOfFile.QuadPart = size;
    if (!SetFileInformationByHandle(h_, FileEndOfFileInfo, &info, sizeof(info))) {
        lastErr_ = GetLastError();
        return false;
    }
    return true;
}

void WinWriter::setTimes(const FILETIME* c, const FILETIME* a, const FILETIME* w) {
    if (h_ != INVALID_HANDLE_VALUE) SetFileTime(h_, c, a, w);
}

void WinWriter::close() {
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    h_ = INVALID_HANDLE_VALUE;
}

// ================================================================ Ordner

static FILETIME ToFileTime(const LARGE_INTEGER& li) {
    FILETIME ft;
    ft.dwLowDateTime = static_cast<DWORD>(li.QuadPart & 0xFFFFFFFF);
    ft.dwHighDateTime = static_cast<DWORD>(static_cast<std::uint64_t>(li.QuadPart) >> 32);
    return ft;
}

static bool IsDotName(const wchar_t* name, size_t len) {
    return (len == 1 && name[0] == L'.') || (len == 2 && name[0] == L'.' && name[1] == L'.');
}

// Rückfall auf FindFirstFile, falls das Dateisystem die moderne Abfrage nicht kann
static bool ListDirectoryFind(const std::wstring& dir, std::vector<DirEntry>& out, DWORD& err) {
    WIN32_FIND_DATAW fd;
    HANDLE f;
    {
        WatchScope ws;
        f = FindFirstFileExW(JoinPath(ToLongPath(dir), L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                             nullptr, FIND_FIRST_EX_LARGE_FETCH);
    }
    if (f == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND;
    }
    bool ok = true;
    while (true) {
        size_t len = wcslen(fd.cFileName);
        if (!IsDotName(fd.cFileName, len)) {
            DirEntry e;
            e.name = fd.cFileName;
            e.attributes = fd.dwFileAttributes;
            e.size = (static_cast<i64>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            e.created = fd.ftCreationTime;
            e.accessed = fd.ftLastAccessTime;
            e.written = fd.ftLastWriteTime;
            out.push_back(std::move(e));
        }
        BOOL more;
        {
            WatchScope ws;
            more = FindNextFileW(f, &fd);
        }
        if (!more) {
            err = GetLastError();
            ok = (err == ERROR_NO_MORE_FILES);
            break;
        }
    }
    FindClose(f);
    return ok;
}

bool ListDirectory(const std::wstring& dir, std::vector<DirEntry>& out, DWORD& err) {
    err = 0;
    out.clear();
    HANDLE h;
    {
        WatchScope ws;
        h = CreateFileW(ToLongPath(dir).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) return ListDirectoryFind(dir, out, err);
        return false;
    }
    std::vector<std::uint64_t> buf(64 * 1024 / sizeof(std::uint64_t));
    bool first = true, ok = true;
    while (true) {
        BOOL r;
        {
            WatchScope ws;
            r = GetFileInformationByHandleEx(h, first ? FileFullDirectoryRestartInfo : FileFullDirectoryInfo, buf.data(),
                                             static_cast<DWORD>(buf.size() * sizeof(std::uint64_t)));
        }
        if (!r) {
            DWORD e = GetLastError();
            if (e == ERROR_NO_MORE_FILES) break;
            if (first && (e == ERROR_INVALID_PARAMETER || e == ERROR_INVALID_FUNCTION || e == ERROR_NOT_SUPPORTED)) {
                CloseHandle(h);
                return ListDirectoryFind(dir, out, err);
            }
            err = e;
            ok = false;
            break;
        }
        first = false;
        auto* base = reinterpret_cast<std::uint8_t*>(buf.data());
        size_t pos = 0;
        while (true) {
            auto* info = reinterpret_cast<FILE_FULL_DIR_INFO*>(base + pos);
            size_t nameLen = info->FileNameLength / sizeof(wchar_t);
            if (!IsDotName(info->FileName, nameLen)) {
                DirEntry e;
                e.name.assign(info->FileName, nameLen);
                e.attributes = info->FileAttributes;
                e.size = info->EndOfFile.QuadPart;
                e.created = ToFileTime(info->CreationTime);
                e.accessed = ToFileTime(info->LastAccessTime);
                e.written = ToFileTime(info->LastWriteTime);
                out.push_back(std::move(e));
            }
            if (info->NextEntryOffset == 0) break;
            pos += info->NextEntryOffset;
        }
    }
    CloseHandle(h);
    return ok;
}

bool GetEntryInfo(const std::wstring& path, DirEntry& out, DWORD& err) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    BOOL ok;
    {
        WatchScope ws;
        ok = GetFileAttributesExW(ToLongPath(path).c_str(), GetFileExInfoStandard, &fad);
    }
    if (!ok) {
        err = GetLastError();
        return false;
    }
    out.name = FileNameOf(path);
    out.attributes = fad.dwFileAttributes;
    out.size = (static_cast<i64>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    out.created = fad.ftCreationTime;
    out.accessed = fad.ftLastAccessTime;
    out.written = fad.ftLastWriteTime;
    return true;
}

// ================================================================ Sonstiges

bool EnableBackupPrivilege() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, L"SeBackupPrivilege", &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr) &&
              GetLastError() == ERROR_SUCCESS;
    CloseHandle(token);
    return ok;
}

std::wstring FormatBytes(i64 bytes) {
    wchar_t buf[64];
    double b = static_cast<double>(bytes);
    if (bytes < 1024) swprintf(buf, 64, L"%lld Byte", static_cast<long long>(bytes));
    else if (b < 1024.0 * 1024) swprintf(buf, 64, L"%.1f KB", b / 1024);
    else if (b < 1024.0 * 1024 * 1024) swprintf(buf, 64, L"%.1f MB", b / (1024 * 1024));
    else if (b < 1024.0 * 1024 * 1024 * 1024) swprintf(buf, 64, L"%.2f GB", b / (1024.0 * 1024 * 1024));
    else swprintf(buf, 64, L"%.2f TB", b / (1024.0 * 1024 * 1024 * 1024));
    std::wstring s = buf;
    std::replace(s.begin(), s.end(), L'.', L',');
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

static std::wstring Trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    size_t a = s.find_first_not_of(' ');
    if (a == std::string::npos) return L"";
    s = s.substr(a);
    return std::wstring(s.begin(), s.end());
}

static int DiskNumberOfVolume(wchar_t letter) {
    wchar_t p[] = L"\\\\.\\X:";
    p[4] = letter;
    HANDLE h = CreateFileW(p, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;
    STORAGE_DEVICE_NUMBER num{};
    DWORD ret = 0;
    int result = -1;
    if (DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &num, sizeof(num), &ret, nullptr))
        result = static_cast<int>(num.DeviceNumber);
    CloseHandle(h);
    return result;
}

std::vector<DriveInfo> ListDrives() {
    std::vector<DriveInfo> list;
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    int systemDisk = sysDir[0] ? DiskNumberOfVolume(sysDir[0]) : -1;

    for (int i = 0; i < 32; ++i) {
        std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(i);
        HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        DWORD ret = 0;
        DISK_GEOMETRY_EX geo{};
        i64 size = 0;
        if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0, &geo, sizeof(geo), &ret, nullptr))
            size = geo.DiskSize.QuadPart;
        std::wstring model;
        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = StorageDeviceProperty;
        q.QueryType = PropertyStandardQuery;
        std::vector<char> out(1024);
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), out.data(), static_cast<DWORD>(out.size()), &ret,
                            nullptr) && ret >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            auto* d = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(out.data());
            auto str = [&](DWORD off) { return (off && off < ret) ? Trim(std::string(out.data() + off)) : std::wstring(); };
            std::wstring vendor = str(d->VendorIdOffset), product = str(d->ProductIdOffset);
            model = vendor.empty() ? product : vendor + L" " + product;
        }
        CloseHandle(h);
        DriveInfo di;
        di.path = path;
        di.label = L"Festplatte " + std::to_wstring(i) + L": " + (model.empty() ? L"(unbekannt)" : model) + L"  [" +
                   (size ? FormatBytes(size) : L"? GB") + L"]";
        if (i == systemDisk) di.label += L"  - SYSTEMPLATTE!";
        list.push_back(di);
    }

    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[] = L"X:\\";
        root[0] = static_cast<wchar_t>(L'A' + i);
        UINT type = GetDriveTypeW(root);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
        DriveInfo di;
        di.path = std::wstring(L"\\\\.\\") + root[0] + L":";
        di.label = std::wstring(L"Partition ") + root[0] + L":" + (type == DRIVE_REMOVABLE ? L"  (Wechseldatenträger)" : L"");
        list.push_back(di);
    }
    return list;
}

}  // namespace winio

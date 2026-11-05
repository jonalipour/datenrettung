// Windows-spezifische Ein-/Ausgabe für die Datenrettung.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601  // Windows 7 oder neuer
#endif
#include <windows.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "rescue_core.h"

namespace winio {

// ------------------------------------------------------------ Pfade

bool IsDevicePath(const std::wstring& p);             // \\.\PhysicalDrive1, \\.\E:
std::wstring ToLongPath(const std::wstring& p);       // \\?\ voranstellen
std::wstring JoinPath(const std::wstring& a, const std::wstring& b);
std::wstring ParentPath(const std::wstring& p);
std::wstring FileNameOf(const std::wstring& p);
std::wstring VolumeOf(const std::wstring& p);         // "C:\" usw., leer bei Fehler
std::wstring ErrorText(DWORD err);                    // Windows-Fehlertext (Systemsprache)
bool IsDeviceLostError(DWORD err);

// ------------------------------------------------------------ Wachhund
// Windows-Aufrufe wie CreateFile oder das Auflisten eines Ordners können auf einer
// defekten Platte minutenlang hängen. Der Wachhund bricht sie nach Ablauf der
// Frist mit CancelSynchronousIo ab.
class Watchdog {
public:
    void start(DWORD workerThreadId);
    void stop();
    void arm(DWORD ms);
    void disarm();
    int firedCount() const { return fired_.load(); }

private:
    void loop();
    HANDLE thread_ = nullptr;
    std::thread th_;
    std::atomic<bool> running_{false};
    std::atomic<ULONGLONG> deadline_{0};
    std::atomic<int> fired_{0};
};

extern Watchdog g_watchdog;
extern DWORD g_syncTimeoutMs;

struct WatchScope {
    WatchScope() { g_watchdog.arm(g_syncTimeoutMs); }
    ~WatchScope() { g_watchdog.disarm(); }
};

// ------------------------------------------------------------ Lesen

// Liest ungepuffert (direkt von der Platte, ohne Windows-Cache und Vorauslesen) mit
// hartem Timeout. Hängt ein Lesebefehl im Treiber fest, wird er aufgegeben und mit
// einem neuen Handle weitergemacht, statt das ganze Programm einzufrieren.
class WinReader : public rescue::Reader {
public:
    WinReader(std::wstring path, bool isDevice, DWORD timeoutMs, std::uint32_t maxBlock);
    ~WinReader() override;
    WinReader(const WinReader&) = delete;
    WinReader& operator=(const WinReader&) = delete;

    bool open();                         // false -> lastError()
    rescue::ReadStatus read(rescue::i64 offset, std::uint32_t len, const std::uint8_t*& data,
                            std::uint32_t& got) override;
    std::uint32_t alignment() const override { return align_; }

    rescue::i64 deviceSize() const { return devSize_; }  // nur bei Laufwerken
    void setTimeout(DWORD ms) { timeoutMs_ = ms; }
    DWORD timeout() const { return timeoutMs_; }
    void markLost() { lost_ = true; }  // nächster Lesezugriff meldet "Laufwerk weg"
    DWORD lastError() const { return lastErr_; }
    bool usingBuffered() const { return buffered_; }

    struct Request;  // ein laufender Lesebefehl (Puffer + Event)

private:
    bool reopen();
    rescue::ReadStatus classify(DWORD err);

    std::wstring path_;
    bool isDevice_;
    DWORD timeoutMs_;
    std::uint32_t cap_;
    std::uint32_t align_ = 4096;
    rescue::i64 devSize_ = 0;
    HANDLE h_ = INVALID_HANDLE_VALUE;
    Request* req_ = nullptr;
    bool buffered_ = false;
    bool lost_ = false;
    DWORD lastErr_ = 0;
};

int AbandonedRequestCount();

// ------------------------------------------------------------ Schreiben

class WinWriter : public rescue::Writer {
public:
    ~WinWriter() override { close(); }
    bool open(const std::wstring& path, bool keepExisting);
    bool write(rescue::i64 offset, const void* data, std::uint32_t len) override;
    bool setSize(rescue::i64 size);
    bool makeSparse();  // nicht geschriebene Bereiche belegen keinen Platz (NTFS)
    void setTimes(const FILETIME* c, const FILETIME* a, const FILETIME* w);
    void close();
    DWORD lastError() const { return lastErr_; }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    DWORD lastErr_ = 0;
};

// ------------------------------------------------------------ Ordner

struct DirEntry {
    std::wstring name;
    DWORD attributes = 0;
    rescue::i64 size = 0;
    FILETIME created{}, accessed{}, written{};
    bool isDir() const { return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0; }
    bool isReparse() const { return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0; }
};

// Listet einen Ordner auf. Bei Fehlern mittendrin bleiben die bis dahin gelesenen
// Einträge erhalten (Rückgabe false, err gesetzt).
bool ListDirectory(const std::wstring& dir, std::vector<DirEntry>& out, DWORD& err);
bool GetEntryInfo(const std::wstring& path, DirEntry& out, DWORD& err);

// ------------------------------------------------------------ Sonstiges

bool EnableBackupPrivilege();  // erlaubt Lesen geschützter Ordner (nur als Admin)

struct DriveInfo {
    std::wstring path;     // \\.\PhysicalDrive1 oder \\.\E:
    std::wstring label;    // Anzeige im Menü
};
std::vector<DriveInfo> ListDrives();

std::wstring FormatBytes(rescue::i64 bytes);
std::wstring Utf8ToWide(const std::string& s);
std::string WideToUtf8(const std::wstring& w);

}  // namespace winio

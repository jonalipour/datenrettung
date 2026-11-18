// Ablaufsteuerung einer Rettung: Ordner durchlaufen, Phasen, Fortsetzen, Bericht.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <cstdint>
#include <string>
#include <vector>

#include "win_io.h"

namespace fsr {
struct Catalog;
}

namespace job {

// Gemeinsamer Zustand zwischen laufender Laufwerks-Sicherung und Ergebnisfenster
struct LiveState {
    std::mutex mu;
    std::shared_ptr<const fsr::Catalog> catalog;  // gefundene Dateien (nullptr = noch nicht eingelesen)
    std::wstring imagePath;
    rescue::i64 diskSize = 0;
    rescue::RangeMap missing;      // noch nicht gesichert (Stand: letzte Aktualisierung)
    rescue::RangeMap bad;          // in diesem Lauf als defekt erkannt
    bool scanning = false;         // Verwaltungsdaten werden gerade gelesen
    bool finished = false;         // Sicherung beendet (fertig oder abgebrochen)
    bool complete = false;         // alle Durchgänge vollständig durchlaufen
    std::vector<std::pair<rescue::i64, rescue::i64>> priority;  // vom Benutzer vorgezogene Bereiche
    std::uint64_t prioSeq = 0;      // Nummer der letzten Anforderung (Oberfläche erhöht)
    std::uint64_t prioDoneSeq = 0;  // bis zu dieser Nummer sind alle Anforderungen erledigt
    bool exploreOnly = false;       // Explorer-Modus: nur bei Bedarf lesen
    std::uint64_t rescanSeq = 0;      // Oberfläche erhöht: Dateisysteme neu einlesen (z.B. BitLocker entsperrt)
    std::uint64_t rescanDoneSeq = 0;  // bis hierhin neu eingelesen
    std::uint64_t version = 0;     // wird bei jeder Aktualisierung erhöht
};

struct JobConfig {
    std::wstring src;            // Ordner, Datei oder Laufwerk (\\.\PhysicalDrive1, \\.\E:)
    std::wstring dst;            // Zielordner (bzw. Zieldatei)
    DWORD timeoutMs = 1500;      // max. Wartezeit pro Lesebefehl
    rescue::i64 skipKB = 1024;   // erste Sprungweite hinter einer Fehlerstelle
    int retries = 1;             // zusätzliche Durchgänge über die verbliebenen Fehlerstellen
    bool fineStep = true;        // Phase 2 (defekte Stellen in 4-KB-Schritten nacharbeiten)
    bool keepTimestamps = true;
    std::shared_ptr<LiveState> live;  // nur Laufwerk-Modus: Dateiliste live bereitstellen
    bool treatAsDevice = false;       // Quelle (Datei) wie ein ganzes Laufwerk sichern
    bool exploreOnly = false;         // nur Verwaltungsdaten + angeforderte Dateien lesen (Explorer)
};

// Zustand eines Blocks in der Blockkarte
enum BlockState : std::uint8_t { BlockPending = 0, BlockOk = 1, BlockPartial = 2, BlockBad = 3, BlockCurrent = 4 };

struct JobStats {
    rescue::i64 savedBytes = 0;    // in diesem Lauf gelesen und gesichert
    rescue::i64 missingBytes = 0;  // noch unlesbar (in beschädigten Dateien)
    int okFiles = 0;
    int damagedFiles = 0;
    int failedFiles = 0;           // gar nicht zu öffnen
    double speedMBs = 0;
    ULONGLONG elapsedSec = 0;
    int filePermille = 0;          // Fortschritt des aktuellen Ziels (0..1000)
    std::wstring status;

    // Aktuelles Ziel (Laufwerk/Image oder Datei)
    bool deviceMode = false;       // ganzes Laufwerk als Image
    bool folderMode = false;       // Ordner dateiweise
    int phase = 0;                 // 1 = Kopieren, 2 = Nacharbeiten, 0 = nichts aktiv
    bool finished = false;
    std::wstring targetName;
    rescue::i64 targetSize = 0;
    rescue::i64 targetDone = 0;    // davon schon gesichert (auch aus früheren Läufen)
    rescue::i64 targetBad = 0;     // davon bisher als defekt erkannt
    double etaSec = -1;            // geschätzte Restzeit (-1 = unbekannt)
    std::vector<std::uint8_t> blocks;  // Blockkarte (BlockState), leer = keine Karte
};

struct JobCallbacks {
    std::function<void(const std::wstring&)> log;
    std::function<void(const JobStats&)> stats;
    std::function<void(const std::wstring&)> autoPaused;  // Laufwerk weg -> Pause
    std::function<void()> catalogReady;                    // Dateiliste ist eingelesen
};

extern std::atomic<bool> g_paused;
extern std::atomic<bool> g_cancel;

// Schreibt eine Zeile ins Protokoll (Datei + Oberfläche). Thread-sicher.
void Log(const std::wstring& line);

// Prüft die Eingaben. Liefert eine Fehlermeldung oder "" wenn alles passt.
// warning wird gesetzt, wenn Quelle und Ziel auf demselben Laufwerk liegen.
std::wstring Validate(const JobConfig& cfg, std::wstring& warning);

// Führt die Rettung aus (blockiert; im Arbeits-Thread aufrufen).
void Run(const JobConfig& cfg, const JobCallbacks& cb);

}  // namespace job

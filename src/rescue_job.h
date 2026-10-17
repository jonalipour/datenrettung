// Ablaufsteuerung einer Rettung: Ordner durchlaufen, Phasen, Fortsetzen, Bericht.
#pragma once

#include <atomic>
#include <functional>
#include <string>

#include "win_io.h"

namespace job {

struct JobConfig {
    std::wstring src;            // Ordner, Datei oder Laufwerk (\\.\PhysicalDrive1, \\.\E:)
    std::wstring dst;            // Zielordner (bzw. Zieldatei)
    DWORD timeoutMs = 1500;      // max. Wartezeit pro Lesebefehl
    rescue::i64 skipKB = 1024;   // erste Sprungweite hinter einer Fehlerstelle
    int retries = 1;             // zusätzliche Durchgänge über die verbliebenen Fehlerstellen
    bool fineStep = true;        // Phase 2 (defekte Stellen in 4-KB-Schritten nacharbeiten)
    bool keepTimestamps = true;
};

struct JobStats {
    rescue::i64 savedBytes = 0;    // in diesem Lauf gerettet
    rescue::i64 missingBytes = 0;  // noch unlesbar (in beschädigten Dateien)
    int okFiles = 0;
    int damagedFiles = 0;
    int failedFiles = 0;           // gar nicht zu öffnen
    double speedMBs = 0;
    ULONGLONG elapsedSec = 0;
    int filePermille = 0;          // Fortschritt der aktuellen Datei (0..1000)
    std::wstring status;
};

struct JobCallbacks {
    std::function<void(const std::wstring&)> log;
    std::function<void(const JobStats&)> stats;
    std::function<void(const std::wstring&)> autoPaused;  // Laufwerk weg -> Pause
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

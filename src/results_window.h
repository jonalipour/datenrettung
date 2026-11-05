// Fenster "Gefundene Dateien": Ordnerbaum, Typ-Filter, Vorschau, Auswahl und Wiederherstellung.
#pragma once

#include <memory>
#include <string>

#include "rescue_job.h"

namespace results {

// Zeigt die Dateien einer laufenden (oder beendeten) Laufwerks-Sicherung.
void ShowLive(HWND owner, std::shared_ptr<job::LiveState> live);

// Öffnet ein vorhandenes Abbild (.img/.dd; eine *.rettung-map daneben wird berücksichtigt).
void OpenImageFile(HWND owner, const std::wstring& path);

// Muss in der Nachrichtenschleife vor TranslateMessage aufgerufen werden (Tastatur im Fenster).
bool PreTranslate(MSG* m);

// Kommandozeile/Test: alle Dateien eines Abbilds wiederherstellen. Rückgabe: Anzahl Dateien.
int RestoreAllCli(const std::wstring& image, const std::wstring& target, bool withDeleted);

// Test: Datei wie ein Laufwerk im Explorer-Modus durchsuchen und alle Dateien direkt wiederherstellen.
int ExplorerRestoreCli(const std::wstring& source, const std::wstring& cache, const std::wstring& target, bool withDeleted);

}  // namespace results

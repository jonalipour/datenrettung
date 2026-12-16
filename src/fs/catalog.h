// Katalog der gefundenen Dateien und Zugriff auf Datenträger-Abbilder.
//
// Die Dateisystem-Leser (FAT, exFAT, NTFS) bauen aus den Verwaltungsdaten eines
// Datenträgers einen Katalog: Ordnerbaum, Namen, Größen, Zeitstempel und – das
// Wichtigste – wo die Daten jeder Datei auf dem Datenträger liegen (Extents).
// Damit kann jede Datei später gezielt aus dem Abbild herausgeholt werden, und man
// weiß genau, ob sie einen defekten Bereich berührt.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "../rescue_core.h"

namespace fsr {

using i64 = std::int64_t;

// ------------------------------------------------------------ Datenquelle

// Liest Bytes eines Datenträgers (Abbild-Datei oder Live-Laufwerk).
class Source {
public:
    virtual ~Source() = default;
    // Liest [off, off+len). Unlesbare/fehlende Teile werden mit 0 gefüllt.
    // Rückgabe: Anzahl der Bytes, die unlesbar waren (0 = alles gut).
    virtual i64 read(i64 off, void* buf, std::size_t len) = 0;
    virtual i64 size() const = 0;
};

// Fenster auf eine Quelle (z.B. eine Partition)
class SubSource : public Source {
public:
    SubSource(Source& base, i64 offset, i64 length) : base_(base), off_(offset), len_(length) {}
    i64 read(i64 off, void* buf, std::size_t len) override;
    i64 size() const override { return len_; }

private:
    Source& base_;
    i64 off_, len_;
};

// Abbild-Datei; optional mit Karte der fehlenden (unlesbaren) Bereiche.
class FileSource : public Source {
public:
    ~FileSource() override;
    bool open(const std::string& utf8Path);
#ifdef _WIN32
    bool open(const std::wstring& path);
#endif
    void setMissing(const rescue::RangeMap* missing) { missing_ = missing; }
    i64 read(i64 off, void* buf, std::size_t len) override;
    i64 size() const override { return size_; }
    void setSize(i64 s) { size_ = s; }  // z.B. Größe laut Fortschrittskarte

private:
    std::FILE* f_ = nullptr;
    i64 size_ = 0;
    i64 fileSize_ = 0;
    const rescue::RangeMap* missing_ = nullptr;
};

// ------------------------------------------------------------ Katalog

enum Category : std::uint8_t {
    CatOther = 0, CatImage, CatVideo, CatAudio, CatDocument, CatMail, CatArchive, CatCount
};
const char* CategoryName(Category c);  // deutsch, UTF-8
Category CategoryFromName(const std::string& utf8Name);

enum NodeFlags : std::uint32_t {
    NodeDir = 1u << 0,
    NodeDeleted = 1u << 1,      // gelöschte Datei (noch auffindbar)
    NodeOrphan = 1u << 2,       // Ordner unbekannt
    NodeCompressed = 1u << 3,   // NTFS-komprimiert
    NodeEncrypted = 1u << 4,    // EFS-verschlüsselt (nicht lesbar)
    NodeTruncated = 1u << 5,    // Cluster-Kette kürzer als Dateigröße
    NodeGuessed = 1u << 6,      // Lage nur geschätzt (gelöscht, zusammenhängend angenommen)
    NodeOverwritten = 1u << 7,  // Bereiche inzwischen von anderen Dateien belegt
    NodeVolume = 1u << 8,       // Wurzel einer Partition
    NodeVirtual = 1u << 9,      // künstlicher Ordner (z.B. "Verwaiste Dateien")
    NodeHidden = 1u << 10,
    NodeSystem = 1u << 11,
    NodeMetaDamaged = 1u << 12, // Verwaltungsdaten der Datei waren teilweise unlesbar
    NodeDetached = 1u << 13,    // gehört zu Systemdaten, wird nicht angezeigt
    NodeLocked = 1u << 14,      // Wurzel eines gesperrten (verschlüsselten) Laufwerks
    NodeMacCompressed = 1u << 15,  // macOS-komprimiert (decmpfs) – Inhalt nicht lesbar
};

struct Extent {
    i64 fileOffset;  // Position in der Datei
    i64 diskOffset;  // Position auf dem Datenträger (-1 = Lücke, liefert Nullen)
    i64 length;
};

struct Node {
    std::string name;                 // UTF-8
    std::int32_t parent = -1;
    std::uint32_t flags = 0;
    i64 size = 0;
    std::int64_t created = 0, modified = 0, accessed = 0;  // FILETIME (100 ns seit 1601), 0 = unbekannt
    std::vector<Extent> extents;
    std::string resident;             // kleine Dateien, deren Inhalt direkt in den Verwaltungsdaten steht
    Category category = CatOther;
    std::uint32_t compUnit = 0;       // NTFS-Kompression: Größe einer Kompressionseinheit
    std::vector<std::int32_t> children;

    bool isDir() const { return (flags & NodeDir) != 0; }
};

// Gesperrtes BitLocker-Laufwerk (Schlüssel fehlt noch)
struct LockedVolume {
    std::int32_t root = -1;  // Knoten im Katalog
    i64 offset = 0, size = 0;
    std::string guid, description, method;
    std::vector<std::string> recoveryKeyIds;  // BitLocker-Wiederherstellungsschlüssel-ID(s)
    bool recoveryKey = false, password = false, tpm = false;  // vorhandene Schutzarten
};

struct Catalog {
    std::vector<Node> nodes;
    std::vector<std::int32_t> roots;  // Partitionen
    std::vector<std::string> notes;   // Hinweise für das Protokoll
    std::vector<LockedVolume> locked; // gesperrte BitLocker-Laufwerke
    int unreadableVolumes = 0;        // z.B. FileVault-verschlüsselte Mac-Volumes

    std::int32_t add(Node n);         // hängt an Elternteil an
    std::string path(std::int32_t idx) const;  // "Partition 1\Ordner\Datei"
    void finish();                    // Kategorien setzen, Kinder sortieren
    std::size_t fileCount() const;
};

// Fortschritt beim Einlesen: Text + Anzahl Einträge; false = abbrechen
using ScanProgress = std::function<bool(const std::string& status, std::size_t found)>;

// Sucht Partitionen und liest alle erkannten Dateisysteme ein.
// Rückgabe false nur bei Abbruch.
bool ScanDisk(Source& disk, Catalog& out, const ScanProgress& progress);

// Tiefensuche: durchsucht den ganzen Datenträger nach Dateianfängen (JPEG, PNG, MP4/MOV,
// PDF, Office, MP3, ...) und hängt die Funde unter "Tiefensuche" an. Bereiche in 'missing'
// werden übersprungen. progress(erledigt, gesamt, funde) -> false = abbrechen.
bool CarveDisk(Source& disk, const rescue::RangeMap* missing, Catalog& cat,
               const std::function<bool(i64 done, i64 total, std::size_t found)>& progress);

// Diagnose in Klartext: Partitionstabelle, Bootsektoren, Anteil leerer/unlesbarer Bereiche.
std::vector<std::string> DiagnoseDisk(Source& disk, const rescue::RangeMap* missing);

// Liest die Daten einer Datei. write(dateiOffset, daten, länge) -> false = Abbruch.
// Rückgabe: Anzahl unlesbarer Bytes (mit Nullen gefüllt), -1 bei Abbruch.
i64 ExtractNode(Source& disk, const Node& n, const std::function<bool(i64, const void*, std::size_t)>& write);

// Bereiche auf dem Datenträger, die zum Lesen der Datei gebraucht werden – auf ganze 4-KB-Blöcke
// gerundet (verschlüsselte Laufwerke brauchen immer den ganzen Sektor zum Entschlüsseln).
void AppendReadRanges(const Node& n, std::vector<std::pair<i64, i64>>& out);

// Wie viele Bytes der Datei liegen in [ranges]? (z.B. defekte oder noch fehlende Bereiche)
i64 BytesInRanges(const Node& n, const rescue::RangeMap& ranges);

// Prüft, ob der Dateianfang zum Dateityp passt:
//  1 = passt, 0 = passt nicht (vermutlich überschrieben), -1 = Typ unbekannt, -2 = nur Nullen
int CheckHeader(const std::string& utf8Name, const std::uint8_t* p, std::size_t n);

// Macht einen Namen für Windows gültig (verbotene Zeichen, reservierte Namen, Punkte am Ende)
std::string SafeFileName(const std::string& utf8Name);

// ------------------------------------------------------------ Hilfen (intern, auch für Tests)

// Entpackt NTFS-komprimierte Daten (LZNT1). Rückgabe: erzeugte Bytes.
std::size_t Lznt1Decompress(const std::uint8_t* in, std::size_t inLen, std::uint8_t* out, std::size_t outLen);

std::string Utf16ToUtf8(const std::uint16_t* s, std::size_t len);
// Mac-Dateinamen sind oft "zerlegt" (a + Trema statt ä). Für Windows zusammensetzen.
std::string ComposeMacName(const std::string& utf8);
std::int64_t DosTimeToFileTime(std::uint16_t date, std::uint16_t time, int extraMs = 0);
std::string FormatSize(i64 bytes);

}  // namespace fsr

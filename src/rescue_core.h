// Plattformunabhängiger Kern der Datenrettung.
//
// Arbeitsweise (angelehnt an GNU ddrescue):
//   Phase 1 "Kopieren":   große Blöcke lesen, bei Fehlern sofort weiterspringen
//                          (Sprungweite wächst bei mehreren Fehlern hintereinander).
//   Phase 2 "Eingrenzen": jede Fehlerzone von vorne und von hinten in 4-KB-Schritten
//                          lesen, bis man auf den defekten Kern trifft.
//   Phase 3 "Auskratzen": den Rest Sektor für Sektor lesen, ggf. mehrfach.
//
// Welche Bytes noch fehlen, steht in einer RangeMap. Die Karte kann gespeichert
// und später wieder geladen werden, damit eine Rettung fortgesetzt werden kann.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace rescue {

using i64 = std::int64_t;

// Menge nicht überlappender, halboffener Bereiche [start, end).
// Hier: die Bereiche, die noch NICHT gerettet sind.
class RangeMap {
public:
    void add(i64 start, i64 end);
    void remove(i64 start, i64 end);
    void clear() { m_.clear(); }
    bool empty() const { return m_.empty(); }
    i64 totalBytes() const;
    std::size_t count() const { return m_.size(); }
    std::vector<std::pair<i64, i64>> list() const;
    bool contains(i64 pos) const;
    i64 bytesIn(i64 start, i64 end) const;  // wie viele Bytes von [start,end) in der Menge liegen

    // Teilmenge innerhalb [start, end) bzw. diesen Abschnitt durch 'part' ersetzen
    RangeMap slice(i64 start, i64 end) const;
    void assignRange(i64 start, i64 end, const RangeMap& part);

    // Ruft f(s, e) für jeden Teil der Menge innerhalb von [start, end) auf.
    template <class F>
    void forEachIn(i64 start, i64 end, F f) const {
        if (end <= start || m_.empty()) return;
        auto it = m_.upper_bound(start);
        if (it != m_.begin()) --it;
        for (; it != m_.end() && it->first < end; ++it) {
            i64 s = it->first > start ? it->first : start;
            i64 e = it->second < end ? it->second : end;
            if (e > s) f(s, e);
        }
    }

    // Textformat:
    //   # datenrettung-map 1
    //   size <dateigroesse>
    //   <start> <ende>
    std::string serialize(i64 size) const;
    static bool parse(const std::string& text, i64& size, RangeMap& out);

private:
    std::map<i64, i64> m_;  // start -> end
};

enum class ReadStatus {
    Ok,          // gelesen (got kann bei Dateiende kleiner sein)
    BadData,     // Lesefehler (CRC, Sektor nicht gefunden, ...)
    Timeout,     // Laufwerk hat nicht rechtzeitig geantwortet
    DeviceLost,  // Laufwerk ist weg / antwortet gar nicht mehr
};

class Reader {
public:
    virtual ~Reader() = default;
    // offset ist ein Vielfaches von alignment(). Die Daten liegen in einem Puffer
    // des Readers und bleiben bis zum nächsten Aufruf gültig.
    virtual ReadStatus read(i64 offset, std::uint32_t len, const std::uint8_t*& data, std::uint32_t& got) = 0;
    virtual std::uint32_t alignment() const = 0;
};

class Writer {
public:
    virtual ~Writer() = default;
    virtual bool write(i64 offset, const void* data, std::uint32_t len) = 0;
};

struct Config {
    std::uint32_t blockSize = 1u << 20;   // Phase 1: 1 MB pro Lesezugriff
    std::uint32_t fineSize = 4096;        // Phase 2/3: ein 4-KB-Sektor
    i64 minSkip = 1 << 20;                // erste Sprungweite nach Fehler
    i64 maxSkip = i64(256) << 20;         // größte Sprungweite
    int maxTimeoutsInRow = 3;             // Phase 3: danach Bereich vorerst überspringen
};

enum class PassResult { Done, Stopped, DeviceLost, WriteFailed };

struct Hooks {
    // Wird regelmäßig aufgerufen. Blockiert bei Pause, liefert false bei Abbruch.
    std::function<bool()> checkpoint;
    // Neu gerettete Bytes und der gerade geschriebene Bereich [offset, offset+length).
    std::function<void(i64 recoveredBytes, i64 offset, i64 length)> progress;
    // Ein Lesefehler ist aufgetreten.
    std::function<void(ReadStatus status, i64 offset, i64 length)> error;
};

// Zustand des Überspringens, der über mehrere Aufrufe erhalten bleiben kann (abschnittsweises Kopieren)
struct CopyState {
    i64 skip = 0;
    int errorsInRow = 0;
    i64 nextOffset = 0;  // wo es nach dem letzten Aufruf weitergehen würde (kann hinter einem Sprung liegen)
};

PassResult copyPass(Reader& r, Writer& w, RangeMap& missing, const Config& cfg, const Hooks& hooks,
                    CopyState* state = nullptr);
PassResult trimPass(Reader& r, Writer& w, RangeMap& missing, const Config& cfg, const Hooks& hooks);
PassResult scrapePass(Reader& r, Writer& w, RangeMap& missing, const Config& cfg, const Hooks& hooks);

}  // namespace rescue

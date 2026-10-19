// Tests für den Rettungs-Kern mit einem simulierten, defekten Laufwerk.
#include "../src/rescue_core.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>

using namespace rescue;

static int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FEHLER %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

// Simuliertes Laufwerk: Sektoren können dauerhaft defekt sein, hängen (Timeout)
// oder erst nach n Fehlversuchen lesbar werden.
class SimReader : public Reader {
public:
    explicit SimReader(i64 size) : data_(static_cast<size_t>(size)), buf_(1 << 20) {
        for (size_t i = 0; i < data_.size(); ++i) data_[i] = static_cast<uint8_t>((i * 31 + 7) & 0xFF);
    }
    std::set<i64> bad, hang;      // Sektornummern (4 KB)
    std::map<i64, int> flaky;     // Sektor -> Anzahl Fehlversuche bevor er lesbar ist
    int reads = 0;
    std::vector<i64> offsets;

    ReadStatus read(i64 off, uint32_t len, const uint8_t*& out, uint32_t& got) override {
        ++reads;
        offsets.push_back(off);
        got = 0;
        if (off % 4096 != 0) { std::printf("unausgerichteter Zugriff %lld\n", (long long)off); std::abort(); }
        i64 size = static_cast<i64>(data_.size());
        if (off >= size) { out = buf_.data(); return ReadStatus::Ok; }
        i64 end = std::min<i64>(off + len, size);
        for (i64 s = off / 4096; s * 4096 < end; ++s) {
            if (hang.count(s)) return ReadStatus::Timeout;
            if (bad.count(s)) return ReadStatus::BadData;
            auto f = flaky.find(s);
            if (f != flaky.end() && f->second > 0) { --f->second; return ReadStatus::BadData; }
        }
        std::memcpy(buf_.data(), &data_[static_cast<size_t>(off)], static_cast<size_t>(end - off));
        got = static_cast<uint32_t>(end - off);
        out = buf_.data();
        return ReadStatus::Ok;
    }
    uint32_t alignment() const override { return 4096; }
    const std::vector<uint8_t>& data() const { return data_; }

private:
    std::vector<uint8_t> data_;
    std::vector<uint8_t> buf_;
};

class MemWriter : public Writer {
public:
    explicit MemWriter(i64 size) : out(static_cast<size_t>(size), 0) {}
    std::vector<uint8_t> out;
    bool failAll = false;
    bool write(i64 off, const void* d, uint32_t len) override {
        if (failAll) return false;
        std::memcpy(&out[static_cast<size_t>(off)], d, len);
        return true;
    }
};

static void runAll(SimReader& r, MemWriter& w, RangeMap& m, const Config& cfg, int retries) {
    Hooks h;
    CHECK(copyPass(r, w, m, cfg, h) == PassResult::Done);
    CHECK(trimPass(r, w, m, cfg, h) == PassResult::Done);
    for (int i = 0; i <= retries && !m.empty(); ++i) CHECK(scrapePass(r, w, m, cfg, h) == PassResult::Done);
}

// Alles außerhalb der defekten Sektoren muss exakt gerettet sein, die defekten fehlen.
static void verify(const SimReader& r, const MemWriter& w, const RangeMap& m, const std::set<i64>& lost) {
    i64 size = static_cast<i64>(r.data().size());
    i64 expectedMissing = 0;
    for (i64 s : lost) expectedMissing += std::min<i64>(4096, size - s * 4096);
    CHECK(m.totalBytes() == expectedMissing);
    for (i64 sec = 0; sec * 4096 < size; ++sec) {
        i64 off = sec * 4096, len = std::min<i64>(4096, size - off);
        if (lost.count(sec)) {
            if (!m.contains(off) || !m.contains(off + len - 1)) { CHECK(!"defekter Sektor nicht als fehlend markiert"); return; }
        } else if (std::memcmp(&w.out[static_cast<size_t>(off)], &r.data()[static_cast<size_t>(off)], static_cast<size_t>(len)) != 0) {
            std::printf("  Sektor %lld falsch\n", (long long)sec);
            CHECK(false);
            return;
        }
    }
}

static void testRangeMap() {
    RangeMap m;
    m.add(0, 100);
    m.remove(10, 20);
    CHECK(m.count() == 2 && m.totalBytes() == 90);
    m.add(15, 25);
    CHECK(m.count() == 2 && m.totalBytes() == 95);  // [0,10) [15,100)
    m.add(5, 30);
    CHECK(m.count() == 1 && m.totalBytes() == 100);
    m.remove(0, 100);
    CHECK(m.empty());
    m.add(10, 20); m.add(30, 40); m.add(20, 30);
    CHECK(m.count() == 1 && m.totalBytes() == 30);
    m.remove(0, 15); m.remove(35, 50);
    CHECK(m.list().size() == 1 && m.list()[0].first == 15 && m.list()[0].second == 35);
    m.add(50, 60);
    CHECK(m.bytesIn(0, 100) == 30 && m.bytesIn(20, 55) == 20 && m.bytesIn(35, 50) == 0 && m.bytesIn(58, 70) == 2);

    RangeMap a; a.add(4096, 8192); a.add(1 << 20, (1 << 20) + 512);
    std::string txt = a.serialize(5000000);
    RangeMap b; i64 size = 0;
    CHECK(RangeMap::parse(txt, size, b));
    CHECK(size == 5000000 && b.list() == a.list());
    CHECK(!RangeMap::parse("kaputt", size, b));
}

static void testCleanFile() {
    const i64 size = 5 * 1024 * 1024 + 123;  // nicht sektorgenau
    SimReader r(size); MemWriter w(size); RangeMap m; m.add(0, size);
    runAll(r, w, m, Config{}, 1);
    verify(r, w, m, {});
}

static void testBadSectors() {
    const i64 size = 20 * 1024 * 1024 + 1000;
    SimReader r(size);
    std::set<i64> lost = {3, 300, 301, 302, 2000, 2001, 5000, static_cast<i64>(size / 4096)};
    r.bad = lost;
    MemWriter w(size); RangeMap m; m.add(0, size);
    runAll(r, w, m, Config{}, 1);
    verify(r, w, m, lost);
}

static void testHangingZoneAndFlaky() {
    const i64 size = 64 * 1024 * 1024;
    SimReader r(size);
    std::set<i64> lost;
    for (i64 s = 4000; s < 4100; ++s) { r.hang.insert(s); lost.insert(s); }  // 400 KB hängende Zone
    for (i64 s = 9000; s < 9003; ++s) { r.bad.insert(s); lost.insert(s); }
    r.flaky[12000] = 2;  // erst beim 3. Versuch lesbar
    MemWriter w(size); RangeMap m; m.add(0, size);
    runAll(r, w, m, Config{}, 3);
    verify(r, w, m, lost);
}

static void testResumeFromMap() {
    const i64 size = 8 * 1024 * 1024;
    SimReader r(size);
    r.bad = {100};
    MemWriter w(size); RangeMap m; m.add(0, size);
    Hooks h;
    int calls = 0;
    h.checkpoint = [&] { return ++calls < 4; };  // nach 3 Blöcken "Abbrechen"
    CHECK(copyPass(r, w, m, Config{}, h) == PassResult::Stopped);
    CHECK(m.totalBytes() > 0);
    // Karte speichern + laden, dann fortsetzen
    i64 sz = 0; RangeMap m2;
    CHECK(RangeMap::parse(m.serialize(size), sz, m2));
    r.offsets.clear();
    runAll(r, w, m2, Config{}, 1);
    // Bereits gerettete Blöcke (1 MB und 2 MB) dürfen nicht erneut gelesen werden
    for (i64 o : r.offsets) CHECK(o < (1 << 20) || o >= (3 << 20));
    verify(r, w, m2, {100});
}

static void testWriteFailure() {
    SimReader r(1 << 20); MemWriter w(1 << 20); w.failAll = true;
    RangeMap m; m.add(0, 1 << 20);
    CHECK(copyPass(r, w, m, Config{}, Hooks{}) == PassResult::WriteFailed);
}

static void testDeadDriveIsFast() {
    // Komplett unlesbare 2-GB-Datei: Phase 1 muss dank wachsender Sprünge schnell durch sein
    const i64 size = i64(2) << 30;
    class DeadReader : public Reader {
    public:
        int reads = 0;
        ReadStatus read(i64, uint32_t, const uint8_t*&, uint32_t& got) override { ++reads; got = 0; return ReadStatus::Timeout; }
        uint32_t alignment() const override { return 4096; }
    } r;
    class NullWriter : public Writer { bool write(i64, const void*, uint32_t) override { return true; } } w;
    RangeMap m; m.add(0, size);
    CHECK(copyPass(r, w, m, Config{}, Hooks{}) == PassResult::Done);
    CHECK(r.reads < 40);
    CHECK(m.totalBytes() == size);
}

static void testChunkedCopy() {
    // abschnittsweise Kopieren mit erhaltenem Sprung-Zustand = gleiches Ergebnis wie am Stück
    const i64 size = 48 * 1024 * 1024;
    SimReader r(size);
    std::set<i64> lost;
    for (i64 s = 2000; s < 2600; ++s) { r.hang.insert(s); lost.insert(s); }
    MemWriter w(size); RangeMap m; m.add(0, size);
    CopyState st;
    const i64 chunk = 4 * 1024 * 1024;
    for (i64 a = 0; a < size;) {
        RangeMap part = m.slice(a, a + chunk);
        CHECK(copyPass(r, w, part, Config{}, Hooks{}, &st) == PassResult::Done);
        m.assignRange(a, a + chunk, part);
        a = std::max(a + chunk, st.nextOffset);
    }
    CHECK(trimPass(r, w, m, Config{}, Hooks{}) == PassResult::Done);
    CHECK(scrapePass(r, w, m, Config{}, Hooks{}) == PassResult::Done);
    verify(r, w, m, lost);
    RangeMap x; x.add(0, 100); x.add(200, 300);
    RangeMap sl = x.slice(50, 250);
    CHECK(sl.totalBytes() == 100);
    RangeMap repl; repl.add(60, 70);
    x.assignRange(50, 250, repl);
    CHECK(x.totalBytes() == 50 + 10 + 50);
}

int main() {
    testChunkedCopy();
    testRangeMap();
    testCleanFile();
    testBadSectors();
    testHangingZoneAndFlaky();
    testResumeFromMap();
    testWriteFailure();
    testDeadDriveIsFast();
    if (g_failures == 0) std::printf("Alle Tests bestanden.\n");
    return g_failures == 0 ? 0 : 1;
}

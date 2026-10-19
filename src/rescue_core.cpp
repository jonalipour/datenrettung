#include "rescue_core.h"

#include <algorithm>
#include <sstream>

namespace rescue {

// ---------------------------------------------------------------- RangeMap

void RangeMap::add(i64 start, i64 end) {
    if (end <= start) return;
    auto it = m_.upper_bound(start);
    if (it != m_.begin()) {
        auto prev = std::prev(it);
        if (prev->second >= start) {  // überlappt oder grenzt an
            start = prev->first;
            end = std::max(end, prev->second);
            it = m_.erase(prev);
        }
    }
    while (it != m_.end() && it->first <= end) {
        end = std::max(end, it->second);
        it = m_.erase(it);
    }
    m_[start] = end;
}

void RangeMap::remove(i64 start, i64 end) {
    if (end <= start || m_.empty()) return;
    auto it = m_.upper_bound(start);
    if (it != m_.begin()) --it;
    while (it != m_.end() && it->first < end) {
        i64 s = it->first, e = it->second;
        if (e <= start) { ++it; continue; }
        it = m_.erase(it);
        if (s < start) m_[s] = start;
        if (e > end) { m_[end] = e; break; }
    }
}

i64 RangeMap::totalBytes() const {
    i64 t = 0;
    for (const auto& kv : m_) t += kv.second - kv.first;
    return t;
}

std::vector<std::pair<i64, i64>> RangeMap::list() const {
    return std::vector<std::pair<i64, i64>>(m_.begin(), m_.end());
}

bool RangeMap::contains(i64 pos) const {
    auto it = m_.upper_bound(pos);
    if (it == m_.begin()) return false;
    --it;
    return pos >= it->first && pos < it->second;
}

i64 RangeMap::bytesIn(i64 start, i64 end) const {
    if (end <= start || m_.empty()) return 0;
    auto it = m_.upper_bound(start);
    if (it != m_.begin()) --it;
    i64 total = 0;
    for (; it != m_.end() && it->first < end; ++it) {
        i64 s = std::max(start, it->first), e = std::min(end, it->second);
        if (e > s) total += e - s;
    }
    return total;
}

RangeMap RangeMap::slice(i64 start, i64 end) const {
    RangeMap r;
    forEachIn(start, end, [&](i64 s, i64 e) { r.m_[s] = e; });
    return r;
}

void RangeMap::assignRange(i64 start, i64 end, const RangeMap& part) {
    remove(start, end);
    part.forEachIn(start, end, [&](i64 s, i64 e) { add(s, e); });
}

std::string RangeMap::serialize(i64 size) const {
    std::ostringstream os;
    os << "# datenrettung-map 1\n";
    os << "size " << size << "\n";
    for (const auto& kv : m_) os << kv.first << " " << kv.second << "\n";
    return os.str();
}

bool RangeMap::parse(const std::string& text, i64& size, RangeMap& out) {
    std::istringstream is(text);
    std::string line;
    bool haveHeader = false, haveSize = false;
    out.clear();
    while (std::getline(is, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line[0] == '#') {
            if (line.find("datenrettung-map") != std::string::npos) haveHeader = true;
            continue;
        }
        std::istringstream ls(line);
        if (line.rfind("size ", 0) == 0) {
            std::string kw;
            ls >> kw >> size;
            if (ls.fail() || size < 0) return false;
            haveSize = true;
            continue;
        }
        i64 s = 0, e = 0;
        ls >> s >> e;
        if (ls.fail() || s < 0 || e < s) return false;
        out.add(s, e);
    }
    return haveHeader && haveSize;
}

// ---------------------------------------------------------------- Passes

namespace {

i64 alignDown(i64 v, i64 a) { return (v / a) * a; }

// Ein Leseversuch inkl. Schreiben ins Ziel. Gibt die Anzahl geretteter Bytes zurück.
struct Attempt {
    ReadStatus status = ReadStatus::BadData;
    i64 saved = 0;
    bool writeFailed = false;
};

Attempt readAndStore(Reader& r, Writer& w, RangeMap& missing, i64 off, i64 len, const Hooks& hooks) {
    Attempt a;
    const std::uint8_t* data = nullptr;
    std::uint32_t got = 0;
    a.status = r.read(off, static_cast<std::uint32_t>(len), data, got);
    if (a.status != ReadStatus::Ok) return a;
    i64 valid = std::min<i64>(got, len);
    if (valid <= 0) {
        // Mitten in der Datei 0 Bytes -> wie ein Lesefehler behandeln
        a.status = ReadStatus::BadData;
        return a;
    }
    if (!w.write(off, data, static_cast<std::uint32_t>(valid))) {
        a.writeFailed = true;
        return a;
    }
    i64 before = missing.totalBytes();
    missing.remove(off, off + valid);
    a.saved = before - missing.totalBytes();
    if (hooks.progress) hooks.progress(a.saved, off, valid);
    if (valid < len) a.status = ReadStatus::BadData;  // Rest dieses Blocks fehlt noch
    return a;
}

bool keepGoing(const Hooks& h) { return !h.checkpoint || h.checkpoint(); }

void reportError(const Hooks& h, ReadStatus s, i64 off, i64 len) {
    if (h.error) h.error(s, off, len);
}

}  // namespace

PassResult copyPass(Reader& r, Writer& w, RangeMap& missing, const Config& cfg, const Hooks& hooks, CopyState* state) {
    const i64 fine = cfg.fineSize;
    CopyState local;
    CopyState& st = state ? *state : local;
    for (const auto& range : missing.list()) {
        const i64 end = range.second;
        i64 off = alignDown(range.first, fine);
        if (!state) {
            st.skip = 0;
            st.errorsInRow = 0;
        }
        while (off < end) {
            if (!keepGoing(hooks)) return PassResult::Stopped;
            i64 len = std::min<i64>(cfg.blockSize, end - off);
            Attempt a = readAndStore(r, w, missing, off, len, hooks);
            if (a.writeFailed) return PassResult::WriteFailed;
            if (a.status == ReadStatus::DeviceLost) return PassResult::DeviceLost;
            if (a.status == ReadStatus::Ok) {
                off += len;
                st.errorsInRow = 0;
                st.skip = 0;
                continue;
            }
            reportError(hooks, a.status, off, len);
            off += len;  // dieser Block bleibt als "fehlt" in der Karte
            ++st.errorsInRow;
            if (a.status == ReadStatus::Timeout || st.errorsInRow >= 2) {
                // Defekte Zone: weiter springen, Sprungweite wächst
                st.skip = (st.skip == 0) ? cfg.minSkip : std::min(st.skip * 2, cfg.maxSkip);
                st.skip = std::max<i64>(fine, alignDown(st.skip, fine));
                off += st.skip;
            }
        }
        st.nextOffset = off;
    }
    return PassResult::Done;
}

PassResult trimPass(Reader& r, Writer& w, RangeMap& missing, const Config& cfg, const Hooks& hooks) {
    const i64 fine = cfg.fineSize;
    for (const auto& range : missing.list()) {
        const i64 end = range.second;
        // Von vorne eingrenzen
        i64 off = alignDown(range.first, fine);
        bool hitError = false;
        while (off < end) {
            if (!keepGoing(hooks)) return PassResult::Stopped;
            i64 len = std::min<i64>(fine, end - off);
            Attempt a = readAndStore(r, w, missing, off, len, hooks);
            if (a.writeFailed) return PassResult::WriteFailed;
            if (a.status == ReadStatus::DeviceLost) return PassResult::DeviceLost;
            if (a.status != ReadStatus::Ok) {
                reportError(hooks, a.status, off, len);
                hitError = true;
                break;
            }
            off += len;
        }
        if (!hitError) continue;
        const i64 firstBad = off;
        // Von hinten eingrenzen
        i64 back = end;
        while (true) {
            if (!keepGoing(hooks)) return PassResult::Stopped;
            i64 sectorStart = alignDown(back - 1, fine);
            if (sectorStart <= firstBad) break;
            Attempt a = readAndStore(r, w, missing, sectorStart, back - sectorStart, hooks);
            if (a.writeFailed) return PassResult::WriteFailed;
            if (a.status == ReadStatus::DeviceLost) return PassResult::DeviceLost;
            if (a.status != ReadStatus::Ok) {
                reportError(hooks, a.status, sectorStart, back - sectorStart);
                break;
            }
            back = sectorStart;
        }
    }
    return PassResult::Done;
}

PassResult scrapePass(Reader& r, Writer& w, RangeMap& missing, const Config& cfg, const Hooks& hooks) {
    const i64 fine = cfg.fineSize;
    for (const auto& range : missing.list()) {
        const i64 end = range.second;
        i64 off = alignDown(range.first, fine);
        int timeoutsInRow = 0;
        while (off < end) {
            if (!keepGoing(hooks)) return PassResult::Stopped;
            i64 len = std::min<i64>(fine, end - off);
            if (!missing.contains(off) && !missing.contains(off + len - 1)) {
                off += len;  // inzwischen schon gerettet
                continue;
            }
            Attempt a = readAndStore(r, w, missing, off, len, hooks);
            if (a.writeFailed) return PassResult::WriteFailed;
            if (a.status == ReadStatus::DeviceLost) return PassResult::DeviceLost;
            if (a.status == ReadStatus::Ok) {
                timeoutsInRow = 0;
            } else {
                reportError(hooks, a.status, off, len);
                if (a.status == ReadStatus::Timeout && ++timeoutsInRow >= cfg.maxTimeoutsInRow) {
                    // Kopf hängt hier dauerhaft -> Stück überspringen, später erneut
                    timeoutsInRow = 0;
                    off += std::max<i64>(fine, alignDown(cfg.minSkip, fine));
                    continue;
                }
            }
            off += len;
        }
    }
    return PassResult::Done;
}

}  // namespace rescue

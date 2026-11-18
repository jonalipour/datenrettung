#include "bitlocker.h"

#include <algorithm>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "fs_internal.h"

namespace fsr {

namespace {

const std::uint8_t kGuidNormal[16] = {0x3b, 0xd6, 0x67, 0x49, 0x29, 0x2e, 0xd8, 0x4a,
                                      0x83, 0x99, 0xf6, 0xa3, 0x39, 0xe3, 0xd0, 0x01};
const std::uint8_t kGuidEow[16] = {0x3b, 0x4d, 0xa8, 0x92, 0x80, 0xdd, 0x0e, 0x4d,
                                   0x9e, 0x4e, 0xb1, 0xe3, 0x28, 0x4e, 0xae, 0xd8};
const i64 kMetaSize = 64 * 1024;

std::uint32_t Crc32(const std::uint8_t* p, std::size_t n) {
    static std::uint32_t table[256];
    static std::once_flag once;
    std::call_once(once, [] {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    });
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::string GuidString(const std::uint8_t* g) {
    char s[40];
    std::snprintf(s, sizeof s, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", U32(g), U16(g + 4), U16(g + 6), g[8],
                  g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return s;
}

// Liest Verwaltungs-Einträge eines VMK (Unter-Einträge) in den Schutz-Eintrag
void ParseVmkEntries(const std::uint8_t* p, std::size_t n, BitLockerProtector& pr) {
    std::size_t pos = 0;
    while (pos + 8 <= n) {
        std::uint16_t size = U16(p + pos), value = U16(p + pos + 4);
        if (size < 8 || pos + size > n) break;
        const std::uint8_t* d = p + pos + 8;
        std::size_t dl = size - 8u;
        if (value == 0x0003 && dl >= 20) {  // gedehnter Schlüssel: Verfahren + Salz
            std::memcpy(pr.salt, d + 4, 16);
        } else if (value == 0x0005 && dl >= 28) {  // AES-CCM-verschlüsselter Schlüssel
            std::memcpy(pr.nonce, d, 12);
            std::memcpy(pr.tag, d + 12, 16);
            pr.encKey.assign(d + 28, d + dl);
        } else if (value == 0x0001 && dl >= 4) {  // Klartext-Schlüssel (BitLocker angehalten)
            pr.clearKey.assign(d + 4, d + dl);
        }
        pos += size;
    }
}

bool ParseMetadata(const std::uint8_t* b, std::size_t avail, BitLockerInfo& info, std::string* why) {
    if (std::memcmp(b, "-FVE-FS-", 8) != 0) {
        if (why) *why = "Verwaltungsblock ohne Kennung";
        return false;
    }
    std::uint16_t version = U16(b + 10);
    if (version != 2) {
        if (why) *why = "BitLocker aus Windows Vista (Version 1) wird nicht unterstützt";
        return false;
    }
    std::size_t blockSize = static_cast<std::size_t>(U16(b + 8)) << 4;
    std::uint32_t metaSize = U32(b + 64);
    if (blockSize > avail || metaSize < 48 || 64 + metaSize > avail) {
        if (why) *why = "Verwaltungsblock beschädigt (Größenangaben)";
        return false;
    }
    info.state = U16(b + 12);
    info.encryptedSize = static_cast<i64>(U64(b + 16));
    for (int i = 0; i < 3; ++i) info.meta[i] = static_cast<i64>(U64(b + 32 + 8 * i));
    info.hdrOffset = static_cast<i64>(U64(b + 56));
    info.hdrSize = static_cast<i64>(U32(b + 28)) * info.sectorSize;
    info.guid = GuidString(b + 64 + 16);
    info.method = U16(b + 64 + 36);
    info.protectors.clear();
    info.fvekEnc.clear();
    const std::uint8_t* e = b + 112;
    std::size_t n = metaSize - 48, pos = 0;
    while (pos + 8 <= n) {
        std::uint16_t size = U16(e + pos), type = U16(e + pos + 2), value = U16(e + pos + 4);
        if (size == 0) break;
        if (size < 8 || pos + size > n) {
            if (why) *why = "Verwaltungseintrag beschädigt";
            return false;
        }
        const std::uint8_t* d = e + pos + 8;
        std::size_t dl = size - 8u;
        if (type == 0x0002 && value == 0x0008 && dl >= 28) {  // Volume Master Key
            BitLockerProtector pr;
            pr.type = U16(d + 26);
            pr.id = GuidString(d);
            for (char& c : pr.id) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            ParseVmkEntries(d + 28, dl - 28, pr);
            info.protectors.push_back(std::move(pr));
        } else if (type == 0x0003 && value == 0x0005 && dl >= 28 && info.fvekEnc.empty()) {  // Laufwerksschlüssel
            std::memcpy(info.fvekNonce, d, 12);
            std::memcpy(info.fvekTag, d + 12, 16);
            info.fvekEnc.assign(d + 28, d + dl);
        } else if (type == 0x000f && dl >= 16) {  // Lage des ausgelagerten Dateisystem-Anfangs
            info.hdrOffset = static_cast<i64>(U64(d));
            info.hdrSize = static_cast<i64>(U64(d + 8));
        } else if (type == 0x0007 && value == 0x0002) {  // Beschreibung
            info.description = Utf16ToUtf8(reinterpret_cast<const std::uint16_t*>(d), dl / 2);
            while (!info.description.empty() && info.description.back() == '\0') info.description.pop_back();
        }
        pos += size;
    }
    if (info.fvekEnc.empty()) {
        if (why) *why = "Laufwerksschlüssel fehlt im Verwaltungsblock";
        return false;
    }
    return true;
}

std::mutex g_keyMu;
std::vector<std::shared_ptr<const BitLockerKey>> g_keys;
std::vector<std::string> g_secrets;

}  // namespace

bool BitLockerInfo::hasProtector(std::uint16_t t) const {
    for (const auto& p : protectors)
        if (p.type == t) return true;
    return false;
}

std::vector<std::string> BitLockerInfo::recoveryKeyIds() const {
    std::vector<std::string> ids;
    for (const auto& p : protectors)
        if (p.type == 0x0800 && !p.id.empty()) ids.push_back(p.id);
    return ids;
}

std::string BitLockerInfo::methodName() const {
    switch (method) {
    case 0x8000: return "AES-CBC 128 Bit + Diffusor";
    case 0x8001: return "AES-CBC 256 Bit + Diffusor";
    case 0x8002: return "AES-CBC 128 Bit";
    case 0x8003: return "AES-CBC 256 Bit";
    case 0x8004: return "XTS-AES 128 Bit";
    case 0x8005: return "XTS-AES 256 Bit";
    default: return "unbekanntes Verfahren";
    }
}

bool IsBitLockerBootSector(const std::uint8_t* s) {
    if (std::memcmp(s + 3, "-FVE-FS-", 8) == 0) return s[0] == 0xEB;
    if (std::memcmp(s + 3, "MSWIN4.1", 8) == 0)
        return std::memcmp(s + 424, kGuidNormal, 16) == 0 || std::memcmp(s + 424, kGuidEow, 16) == 0;
    return false;
}

bool ReadBitLockerInfo(Source& disk, i64 volOffset, BitLockerInfo& info, std::string* why) {
    std::uint8_t s[512];
    if (disk.read(volOffset, s, sizeof s) >= static_cast<i64>(sizeof s) || !IsBitLockerBootSector(s)) {
        if (why) *why = "kein BitLocker-Bootsektor";
        return false;
    }
    info = BitLockerInfo();
    info.volOffset = volOffset;
    info.togo = std::memcmp(s + 3, "MSWIN4.1", 8) == 0;
    std::uint16_t bps = U16(s + 11);
    info.sectorSize = (bps == 512 || bps == 1024 || bps == 2048 || bps == 4096) ? bps : 512;
    if (!info.togo) info.originalStart = static_cast<i64>(U32(s + 28)) * info.sectorSize;
    const int base = info.togo ? 424 : 160;
    i64 offs[3];
    for (int i = 0; i < 3; ++i) offs[i] = static_cast<i64>(U64(s + base + 16 + 8 * i));

    // Drei Kopien der Verwaltungsdaten: die erste mit stimmender Prüfsumme nehmen,
    // sonst die erste, die sich überhaupt lesen lässt (beschädigte Datenträger).
    std::vector<std::uint8_t> blk(static_cast<std::size_t>(kMetaSize) + 512);
    std::string lastWhy = "Verwaltungsblöcke unlesbar";
    int fallback = -1;
    BitLockerInfo fallbackInfo;
    for (int pass = 0; pass < 3; ++pass) {
        i64 o = offs[pass];
        if (o <= 0 || o > (i64(1) << 50)) continue;
        std::fill(blk.begin(), blk.end(), std::uint8_t{0});
        i64 bad = disk.read(volOffset + o, blk.data(), blk.size());
        BitLockerInfo cand = info;
        if (!ParseMetadata(blk.data(), blk.size(), cand, &lastWhy)) continue;
        std::size_t blockSize = static_cast<std::size_t>(U16(blk.data() + 8)) << 4;
        bool crcOk = bad == 0 && blockSize + 8 <= blk.size() && U16(blk.data() + blockSize) >= 8 &&
                     Crc32(blk.data(), blockSize) == U32(blk.data() + blockSize + 4);
        if (crcOk) {
            info = cand;
            fallback = -1;
            break;
        }
        if (fallback < 0) {
            fallback = pass;
            fallbackInfo = cand;
        }
    }
    if (info.fvekEnc.empty()) {
        if (fallback < 0) {
            if (why) *why = lastWhy;
            return false;
        }
        info = fallbackInfo;
    }
    info.volumeSize = info.encryptedSize;
    if (info.hdrSize <= 0 || info.hdrSize > (i64(64) << 20)) info.hdrSize = 0;
    return true;
}

bool ParseRecoveryKey(const std::string& text, std::uint8_t out16[16]) {
    std::string digits;
    for (char c : text) {
        if (c >= '0' && c <= '9') digits += c;
        else if (c != '-' && c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
    }
    if (digits.size() != 48) return false;
    for (int i = 0; i < 8; ++i) {
        long v = std::strtol(digits.substr(static_cast<std::size_t>(i) * 6, 6).c_str(), nullptr, 10);
        if (v % 11 != 0 || v / 11 > 0xFFFF) return false;
        out16[2 * i] = static_cast<std::uint8_t>((v / 11) & 0xFF);
        out16[2 * i + 1] = static_cast<std::uint8_t>((v / 11) >> 8);
    }
    return true;
}

namespace {

// Schlüsselableitung von BitLocker: 2^20 SHA-256-Runden mit Salz
void StretchKey(const std::uint8_t initial[32], const std::uint8_t salt[16], std::uint8_t out[32]) {
    std::uint8_t data[88] = {};
    std::memcpy(data + 32, initial, 32);
    std::memcpy(data + 64, salt, 16);
    for (std::uint64_t i = 0; i < 0x100000; ++i) {
        for (int k = 0; k < 8; ++k) data[80 + k] = static_cast<std::uint8_t>(i >> (8 * k));
        Sha256 h;
        h.update(data, sizeof data);
        h.final(data);
    }
    std::memcpy(out, data, 32);
}

// Entschlüsselt einen AES-CCM-geschützten Schlüssel-Eintrag; liefert die Schlüsselbytes
bool UnwrapKey(const std::uint8_t* key, std::size_t keyLen, const std::uint8_t nonce[12], const std::uint8_t tag[16],
               const std::vector<std::uint8_t>& enc, std::vector<std::uint8_t>& out) {
    Aes a;
    if (enc.size() < 12 || !a.setKey(key, keyLen)) return false;
    std::vector<std::uint8_t> plain(enc.size());
    if (!AesCcmDecrypt(a, nonce, tag, enc.data(), enc.size(), plain.data())) return false;
    if (U16(plain.data()) != enc.size()) return false;
    out.assign(plain.begin() + 12, plain.end());
    return true;
}

std::string Utf8ToUtf16Le(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        std::uint32_t c = static_cast<std::uint8_t>(s[i]);
        int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : 0;
        c = n == 0 ? c : n == 1 ? (c & 0x1F) : n == 2 ? (c & 0x0F) : (c & 0x07);
        ++i;
        for (int k = 0; k < n && i < s.size(); ++k, ++i) c = (c << 6) | (static_cast<std::uint8_t>(s[i]) & 0x3F);
        auto put = [&](std::uint32_t u) {
            out += static_cast<char>(u & 0xFF);
            out += static_cast<char>(u >> 8);
        };
        if (c >= 0x10000) {
            c -= 0x10000;
            put(0xD800 + (c >> 10));
            put(0xDC00 + (c & 0x3FF));
        } else {
            put(c);
        }
    }
    return out;
}

// Sieht die Eingabe wie ein Wiederherstellungsschlüssel mit Tippfehler aus? Dann den Block nennen.
std::string RecoveryKeyTypo(const std::string& text) {
    std::string digits;
    for (char c : text) {
        if (c >= '0' && c <= '9') digits += c;
        else if (c != '-' && c != ' ' && c != '\t' && c != '\r' && c != '\n') return "";
    }
    if (digits.size() < 40) return "";
    if (digits.size() != 48)
        return "Der Wiederherstellungsschlüssel hat 48 Ziffern (8 Blöcke à 6) – eingegeben wurden " +
               std::to_string(digits.size()) + ".";
    for (int i = 0; i < 8; ++i) {
        long v = std::strtol(digits.substr(static_cast<std::size_t>(i) * 6, 6).c_str(), nullptr, 10);
        if (v % 11 != 0 || v / 11 > 0xFFFF)
            return "Tippfehler im Wiederherstellungsschlüssel: Block " + std::to_string(i + 1) + " (" +
                   digits.substr(static_cast<std::size_t>(i) * 6, 6) + ") kann nicht stimmen.";
    }
    return "";
}

}  // namespace

std::shared_ptr<BitLockerKey> UnlockBitLocker(const BitLockerInfo& info, const std::string& secret, std::string* why) {
    std::vector<std::uint8_t> vmk;
    bool triedAny = false;
    std::uint8_t rk[16];
    bool isRecovery = !secret.empty() && ParseRecoveryKey(secret, rk);
    for (const auto& p : info.protectors) {
        if (p.encKey.empty()) continue;
        std::uint8_t derived[32];
        std::vector<std::uint8_t> keyBytes;
        if (p.type == 0x0000 && !p.clearKey.empty()) {
            keyBytes = p.clearKey;
        } else if (p.type == 0x0800 && isRecovery) {
            std::uint8_t initial[32];
            Sha256 h;
            h.update(rk, 16);
            h.final(initial);
            StretchKey(initial, p.salt, derived);
            keyBytes.assign(derived, derived + 32);
        } else if (p.type == 0x2000 && !secret.empty() && !isRecovery) {
            std::string u16 = Utf8ToUtf16Le(secret);
            std::uint8_t initial[32];
            Sha256 h1;
            h1.update(u16.data(), u16.size());
            h1.final(initial);
            Sha256 h2;
            h2.update(initial, 32);
            h2.final(initial);
            StretchKey(initial, p.salt, derived);
            keyBytes.assign(derived, derived + 32);
        } else {
            continue;
        }
        triedAny = true;
        if (UnwrapKey(keyBytes.data(), keyBytes.size(), p.nonce, p.tag, p.encKey, vmk) && vmk.size() >= 32) break;
        vmk.clear();
    }
    if (vmk.empty()) {
        if (why) {
            std::string typo = RecoveryKeyTypo(secret);
            if (!typo.empty()) *why = typo;
            else if (!triedAny && secret.empty()) *why = "Schlüssel nötig";
            else if (!triedAny && isRecovery) *why = "Laufwerk hat keinen Wiederherstellungsschlüssel-Schutz";
            else if (!triedAny) *why = "Laufwerk hat keinen Kennwort-Schutz – bitte den Wiederherstellungsschlüssel (48 Ziffern) eingeben";
            else *why = isRecovery ? "Wiederherstellungsschlüssel passt nicht" : "Kennwort passt nicht";
        }
        return nullptr;
    }
    std::vector<std::uint8_t> fvek;
    if (!UnwrapKey(vmk.data(), 32, info.fvekNonce, info.fvekTag, info.fvekEnc, fvek)) {
        if (why) *why = "Laufwerksschlüssel ließ sich nicht entpacken (Verwaltungsdaten beschädigt?)";
        return nullptr;
    }
    auto key = std::make_shared<BitLockerKey>();
    key->info = info;
    bool ok = false;
    switch (info.method) {
    case 0x8000: ok = fvek.size() >= 48 && key->k1.setKey(fvek.data(), 16) && key->k2.setKey(fvek.data() + 32, 16); break;
    case 0x8001: ok = fvek.size() >= 64 && key->k1.setKey(fvek.data(), 32) && key->k2.setKey(fvek.data() + 32, 32); break;
    case 0x8002: ok = fvek.size() >= 16 && key->k1.setKey(fvek.data(), 16); break;
    case 0x8003: ok = fvek.size() >= 32 && key->k1.setKey(fvek.data(), 32); break;
    case 0x8004: ok = fvek.size() >= 32 && key->k1.setKey(fvek.data(), 16) && key->k2.setKey(fvek.data() + 16, 16); break;
    case 0x8005: ok = fvek.size() >= 64 && key->k1.setKey(fvek.data(), 32) && key->k2.setKey(fvek.data() + 32, 32); break;
    default: break;
    }
    std::fill(fvek.begin(), fvek.end(), std::uint8_t{0});
    std::fill(vmk.begin(), vmk.end(), std::uint8_t{0});
    if (!ok) {
        if (why) *why = "Verschlüsselungsverfahren wird nicht unterstützt";
        return nullptr;
    }
    return key;
}

// ================================================================ Schlüsselbund

void AddBitLockerKey(std::shared_ptr<const BitLockerKey> key) {
    std::lock_guard<std::mutex> lock(g_keyMu);
    for (auto& k : g_keys)
        if (k->info.guid == key->info.guid && k->info.volOffset == key->info.volOffset) {
            k = std::move(key);
            return;
        }
    g_keys.push_back(std::move(key));
}

std::vector<std::shared_ptr<const BitLockerKey>> BitLockerKeys() {
    std::lock_guard<std::mutex> lock(g_keyMu);
    return g_keys;
}

void AddBitLockerSecret(const std::string& secret) {
    std::lock_guard<std::mutex> lock(g_keyMu);
    if (std::find(g_secrets.begin(), g_secrets.end(), secret) == g_secrets.end()) g_secrets.push_back(secret);
}

std::vector<std::string> BitLockerSecrets() {
    std::lock_guard<std::mutex> lock(g_keyMu);
    return g_secrets;
}

// ================================================================ Entschlüsselndes Lesen

DecryptSource::DecryptSource(Source& base, bool keepZeroSectors)
    : base_(base), keys_(BitLockerKeys()), keepZero_(keepZeroSectors) {}

DecryptSource::DecryptSource(Source& base, std::vector<std::shared_ptr<const BitLockerKey>> keys)
    : base_(base), keys_(std::move(keys)), keepZero_(true) {}

void FitBitLockerKey(Source& disk, BitLockerKey& key) {
    // Die Größe in den BitLocker-Verwaltungsdaten kann veraltet sein (z.B. nach Verkleinern der
    // Partition). Maßgeblich ist das entschlüsselte Dateisystem selbst.
    auto tmp = std::make_shared<BitLockerKey>(key);
    DecryptSource dec(disk, std::vector<std::shared_ptr<const BitLockerKey>>{tmp});
    std::uint8_t s[512];
    dec.read(key.info.volOffset, s, sizeof s);
    i64 fsBytes = 0;
    FsType t = DetectFs(s, &fsBytes);
    if (t == FsType::Ntfs || t == FsType::ExFat || t == FsType::Fat) {
        i64 real = (fsBytes + key.info.sectorSize - 1) / key.info.sectorSize * key.info.sectorSize;
        if (real > 0 && (key.info.volumeSize <= 0 || real < key.info.volumeSize)) key.info.volumeSize = real;
        key.fitted = true;
    }
}

std::shared_ptr<BitLockerKey> UnlockAndFit(Source& disk, const BitLockerInfo& info, const std::string& secret,
                                           std::string* why) {
    auto key = UnlockBitLocker(info, secret, why);
    if (key) FitBitLockerKey(disk, *key);
    return key;
}

i64 DecryptSource::readVolume(const BitLockerKey& k, i64 rel, std::uint8_t* buf, std::size_t len) {
    const BitLockerInfo& in = k.info;
    const i64 ss = in.sectorSize;
    i64 bad = base_.read(in.volOffset + rel, buf, len);
    // ausgelagerter Dateisystem-Anfang: steht verschlüsselt an hdrOffset
    if (in.hdrSize > 0 && rel < in.hdrSize) {
        i64 n = std::min<i64>(in.hdrSize - rel, static_cast<i64>(len));
        base_.read(in.volOffset + in.hdrOffset + rel, buf, static_cast<std::size_t>(n));
    }
    auto inZero = [&](i64 v) {
        for (int i = 0; i < 3; ++i)
            if (in.meta[i] > 0 && v >= in.meta[i] && v < in.meta[i] + kMetaSize) return true;
        return in.hdrSize > 0 && v >= in.hdrOffset && v < in.hdrOffset + in.hdrSize;
    };
    static const std::uint8_t zeros[4096] = {};
    for (std::size_t o = 0; o + static_cast<std::size_t>(ss) <= len; o += static_cast<std::size_t>(ss)) {
        i64 v = rel + static_cast<i64>(o);
        std::uint8_t* p = buf + o;
        if (inZero(v)) {
            std::memset(p, 0, static_cast<std::size_t>(ss));
            continue;
        }
        i64 iv = v < in.hdrSize ? in.hdrOffset + v : v;  // Position, mit der verschlüsselt wurde
        if (in.encryptedSize > 0 && iv >= in.encryptedSize) continue;  // noch nicht verschlüsselter Teil
        // ungelesene Sektoren (Nullen) bleiben Nullen statt zu Datenmüll zu werden
        if (keepZero_ && std::memcmp(p, zeros, static_cast<std::size_t>(ss)) == 0) continue;
        switch (in.method) {
        case 0x8000:
        case 0x8001: ElephantDecryptSector(k.k1, k.k2, static_cast<std::uint64_t>(iv), p, static_cast<std::size_t>(ss)); break;
        case 0x8002:
        case 0x8003: CbcDecryptSector(k.k1, static_cast<std::uint64_t>(iv), p, static_cast<std::size_t>(ss)); break;
        default: XtsDecryptSector(k.k1, k.k2, static_cast<std::uint64_t>(iv / ss), p, static_cast<std::size_t>(ss)); break;
        }
    }
    return bad;
}

i64 DecryptSource::read(i64 off, void* out, std::size_t len) {
    if (keys_.empty()) return base_.read(off, out, len);
    auto* b = static_cast<std::uint8_t*>(out);
    const i64 end = off + static_cast<i64>(len);
    i64 bad = 0, pos = off;
    std::vector<std::uint8_t> tmp;
    while (pos < end) {
        // bei Überlappung (Größenangabe zu groß) gilt das Volume, das am nächsten vor pos beginnt
        const BitLockerKey* hit = nullptr;
        i64 next = end;
        for (const auto& k : keys_) {
            i64 s = k->info.volOffset, e = s + k->info.volumeSize;
            if (pos >= s && pos < e && (!hit || s > hit->info.volOffset)) hit = k.get();
            if (s > pos && s < next) next = s;
        }
        if (!hit) {
            bad += base_.read(pos, b + (pos - off), static_cast<std::size_t>(next - pos));
            pos = next;
            continue;
        }
        const i64 vs = hit->info.volOffset, ss = hit->info.sectorSize;
        const i64 segEnd = std::min({end, vs + hit->info.volumeSize, next});
        const i64 a = (pos - vs) / ss * ss, z = (segEnd - vs + ss - 1) / ss * ss;
        tmp.resize(static_cast<std::size_t>(z - a));
        bad += readVolume(*hit, a, tmp.data(), tmp.size());
        std::memcpy(b + (pos - off), tmp.data() + (pos - vs - a), static_cast<std::size_t>(segEnd - pos));
        pos = segEnd;
    }
    return std::min<i64>(bad, static_cast<i64>(len));
}

}  // namespace fsr

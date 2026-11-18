#include "crypto.h"

#include <cstring>

namespace fsr {

// ================================================================ AES

namespace {

inline std::uint32_t Rotl(std::uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
inline std::uint8_t Rotl8(std::uint8_t x, int n) { return static_cast<std::uint8_t>((x << n) | (x >> (8 - n))); }
inline std::uint8_t Mul(std::uint8_t a, std::uint8_t b) {
    std::uint8_t r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = static_cast<std::uint8_t>((a << 1) ^ ((a & 0x80) ? 0x1B : 0));
        b >>= 1;
    }
    return r;
}
inline std::uint32_t Load(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
inline void Store(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
}

struct Tables {
    std::uint8_t sb[256], isb[256];
    std::uint32_t te[4][256], td[4][256];
    Tables() {
        // S-Box aus dem multiplikativen Inversen in GF(2^8) plus affiner Abbildung
        std::uint8_t p = 1, q = 1;
        do {
            p = static_cast<std::uint8_t>(p ^ (p << 1) ^ ((p & 0x80) ? 0x1B : 0));
            q = static_cast<std::uint8_t>(q ^ (q << 1));
            q = static_cast<std::uint8_t>(q ^ (q << 2));
            q = static_cast<std::uint8_t>(q ^ (q << 4));
            if (q & 0x80) q ^= 0x09;
            sb[p] = static_cast<std::uint8_t>(q ^ Rotl8(q, 1) ^ Rotl8(q, 2) ^ Rotl8(q, 3) ^ Rotl8(q, 4) ^ 0x63);
        } while (p != 1);
        sb[0] = 0x63;
        for (int i = 0; i < 256; ++i) isb[sb[i]] = static_cast<std::uint8_t>(i);
        for (int i = 0; i < 256; ++i) {
            std::uint8_t s = sb[i];
            std::uint32_t e = static_cast<std::uint32_t>(Mul(s, 2)) | (static_cast<std::uint32_t>(s) << 8) |
                              (static_cast<std::uint32_t>(s) << 16) | (static_cast<std::uint32_t>(Mul(s, 3)) << 24);
            std::uint8_t v = isb[i];
            std::uint32_t d = static_cast<std::uint32_t>(Mul(v, 14)) | (static_cast<std::uint32_t>(Mul(v, 9)) << 8) |
                              (static_cast<std::uint32_t>(Mul(v, 13)) << 16) | (static_cast<std::uint32_t>(Mul(v, 11)) << 24);
            for (int k = 0; k < 4; ++k) {
                te[k][i] = k ? Rotl(e, 8 * k) : e;
                td[k][i] = k ? Rotl(d, 8 * k) : d;
            }
        }
    }
};

const Tables& T() {
    static const Tables t;
    return t;
}

}  // namespace

bool Aes::setKey(const std::uint8_t* key, std::size_t len) {
    if (len != 16 && len != 32) return false;
    const Tables& t = T();
    const int nk = static_cast<int>(len / 4);
    rounds_ = nk + 6;
    const int total = 4 * (rounds_ + 1);
    for (int i = 0; i < nk; ++i) ek_[i] = Load(key + 4 * i);
    std::uint8_t rcon = 1;
    auto sub = [&](std::uint32_t w) {
        return static_cast<std::uint32_t>(t.sb[w & 0xFF]) | (static_cast<std::uint32_t>(t.sb[(w >> 8) & 0xFF]) << 8) |
               (static_cast<std::uint32_t>(t.sb[(w >> 16) & 0xFF]) << 16) |
               (static_cast<std::uint32_t>(t.sb[w >> 24]) << 24);
    };
    for (int i = nk; i < total; ++i) {
        std::uint32_t w = ek_[i - 1];
        if (i % nk == 0) {
            w = sub((w >> 8) | (w << 24)) ^ rcon;
            rcon = Mul(rcon, 2);
        } else if (nk == 8 && i % nk == 4) {
            w = sub(w);
        }
        ek_[i] = ek_[i - nk] ^ w;
    }
    // Schlüssel für die Entschlüsselung (äquivalente inverse Chiffre)
    for (int r = 0; r <= rounds_; ++r)
        for (int c = 0; c < 4; ++c) {
            std::uint32_t w = ek_[4 * (rounds_ - r) + c];
            if (r > 0 && r < rounds_)
                w = t.td[0][t.sb[w & 0xFF]] ^ t.td[1][t.sb[(w >> 8) & 0xFF]] ^ t.td[2][t.sb[(w >> 16) & 0xFF]] ^
                    t.td[3][t.sb[w >> 24]];
            dk_[4 * r + c] = w;
        }
    return true;
}

void Aes::encrypt(const std::uint8_t in[16], std::uint8_t out[16]) const {
    const Tables& t = T();
    std::uint32_t s[4], n[4];
    for (int c = 0; c < 4; ++c) s[c] = Load(in + 4 * c) ^ ek_[c];
    for (int r = 1; r < rounds_; ++r) {
        for (int c = 0; c < 4; ++c)
            n[c] = t.te[0][s[c] & 0xFF] ^ t.te[1][(s[(c + 1) & 3] >> 8) & 0xFF] ^ t.te[2][(s[(c + 2) & 3] >> 16) & 0xFF] ^
                   t.te[3][s[(c + 3) & 3] >> 24] ^ ek_[4 * r + c];
        std::memcpy(s, n, sizeof s);
    }
    for (int c = 0; c < 4; ++c) {
        std::uint32_t w = static_cast<std::uint32_t>(t.sb[s[c] & 0xFF]) |
                          (static_cast<std::uint32_t>(t.sb[(s[(c + 1) & 3] >> 8) & 0xFF]) << 8) |
                          (static_cast<std::uint32_t>(t.sb[(s[(c + 2) & 3] >> 16) & 0xFF]) << 16) |
                          (static_cast<std::uint32_t>(t.sb[s[(c + 3) & 3] >> 24]) << 24);
        Store(out + 4 * c, w ^ ek_[4 * rounds_ + c]);
    }
}

void Aes::decrypt(const std::uint8_t in[16], std::uint8_t out[16]) const {
    const Tables& t = T();
    std::uint32_t s[4], n[4];
    for (int c = 0; c < 4; ++c) s[c] = Load(in + 4 * c) ^ dk_[c];
    for (int r = 1; r < rounds_; ++r) {
        for (int c = 0; c < 4; ++c)
            n[c] = t.td[0][s[c] & 0xFF] ^ t.td[1][(s[(c + 3) & 3] >> 8) & 0xFF] ^ t.td[2][(s[(c + 2) & 3] >> 16) & 0xFF] ^
                   t.td[3][s[(c + 1) & 3] >> 24] ^ dk_[4 * r + c];
        std::memcpy(s, n, sizeof s);
    }
    for (int c = 0; c < 4; ++c) {
        std::uint32_t w = static_cast<std::uint32_t>(t.isb[s[c] & 0xFF]) |
                          (static_cast<std::uint32_t>(t.isb[(s[(c + 3) & 3] >> 8) & 0xFF]) << 8) |
                          (static_cast<std::uint32_t>(t.isb[(s[(c + 2) & 3] >> 16) & 0xFF]) << 16) |
                          (static_cast<std::uint32_t>(t.isb[s[(c + 1) & 3] >> 24]) << 24);
        Store(out + 4 * c, w ^ dk_[4 * rounds_ + c]);
    }
}

// ================================================================ SHA-256

namespace {
const std::uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
inline std::uint32_t Rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
}  // namespace

Sha256::Sha256() {
    const std::uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(h_, init, sizeof h_);
}

void Sha256::block(const std::uint8_t* p) {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = (static_cast<std::uint32_t>(p[4 * i]) << 24) | (static_cast<std::uint32_t>(p[4 * i + 1]) << 16) |
               (static_cast<std::uint32_t>(p[4 * i + 2]) << 8) | p[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
        std::uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        std::uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
        std::uint32_t t1 = h + (Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25)) + ((e & f) ^ (~e & g)) + kK[i] + w[i];
        std::uint32_t t2 = (Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
    h_[5] += f;
    h_[6] += g;
    h_[7] += h;
}

void Sha256::update(const void* data, std::size_t len) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    total_ += len;
    while (len > 0) {
        if (used_ == 0 && len >= 64) {
            block(p);
            p += 64;
            len -= 64;
            continue;
        }
        std::size_t n = 64 - used_ < len ? 64 - used_ : len;
        std::memcpy(buf_ + used_, p, n);
        used_ += n;
        p += n;
        len -= n;
        if (used_ == 64) {
            block(buf_);
            used_ = 0;
        }
    }
}

void Sha256::final(std::uint8_t out[32]) {
    std::uint64_t bits = total_ * 8;
    std::uint8_t pad = 0x80;
    update(&pad, 1);
    std::uint8_t zero = 0;
    while (used_ != 56) update(&zero, 1);
    std::uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = static_cast<std::uint8_t>(bits >> (56 - 8 * i));
    update(len, 8);
    for (int i = 0; i < 8; ++i) {
        out[4 * i] = static_cast<std::uint8_t>(h_[i] >> 24);
        out[4 * i + 1] = static_cast<std::uint8_t>(h_[i] >> 16);
        out[4 * i + 2] = static_cast<std::uint8_t>(h_[i] >> 8);
        out[4 * i + 3] = static_cast<std::uint8_t>(h_[i]);
    }
}

// ================================================================ Betriebsarten

bool AesCcmDecrypt(const Aes& key, const std::uint8_t nonce[12], const std::uint8_t tag[16], const std::uint8_t* in,
                   std::size_t len, std::uint8_t* out) {
    // Zählerblock: Flags (L-1 = 2), Nonce, 3-Byte-Zähler
    std::uint8_t ctr[16] = {2}, ks[16];
    std::memcpy(ctr + 1, nonce, 12);
    for (std::size_t off = 0; off < len; off += 16) {
        std::uint32_t i = static_cast<std::uint32_t>(off / 16 + 1);
        ctr[13] = static_cast<std::uint8_t>(i >> 16);
        ctr[14] = static_cast<std::uint8_t>(i >> 8);
        ctr[15] = static_cast<std::uint8_t>(i);
        key.encrypt(ctr, ks);
        for (std::size_t k = 0; k < 16 && off + k < len; ++k) out[off + k] = in[off + k] ^ ks[k];
    }
    // CBC-MAC über B0 und den Klartext
    std::uint8_t mac[16] = {0x3A};  // Adata=0, M=16 -> (16-2)/2 << 3, L-1 = 2
    std::memcpy(mac + 1, nonce, 12);
    mac[13] = static_cast<std::uint8_t>(len >> 16);
    mac[14] = static_cast<std::uint8_t>(len >> 8);
    mac[15] = static_cast<std::uint8_t>(len);
    key.encrypt(mac, mac);
    for (std::size_t off = 0; off < len; off += 16) {
        for (std::size_t k = 0; k < 16 && off + k < len; ++k) mac[k] ^= out[off + k];
        key.encrypt(mac, mac);
    }
    ctr[13] = ctr[14] = ctr[15] = 0;
    key.encrypt(ctr, ks);
    std::uint8_t diff = 0;
    for (int k = 0; k < 16; ++k) diff |= static_cast<std::uint8_t>(mac[k] ^ ks[k] ^ tag[k]);
    return diff == 0;
}

void XtsDecryptSector(const Aes& data, const Aes& tweak, std::uint64_t sectorNumber, std::uint8_t* buf, std::size_t len) {
    std::uint8_t t[16] = {}, x[16];
    for (int i = 0; i < 8; ++i) t[i] = static_cast<std::uint8_t>(sectorNumber >> (8 * i));
    tweak.encrypt(t, t);
    for (std::size_t off = 0; off + 16 <= len; off += 16) {
        for (int k = 0; k < 16; ++k) x[k] = buf[off + k] ^ t[k];
        data.decrypt(x, x);
        for (int k = 0; k < 16; ++k) buf[off + k] = x[k] ^ t[k];
        // Tweak mit alpha multiplizieren (GF(2^128), little endian)
        std::uint8_t carry = 0;
        for (int k = 0; k < 16; ++k) {
            std::uint8_t c = static_cast<std::uint8_t>(t[k] >> 7);
            t[k] = static_cast<std::uint8_t>((t[k] << 1) | carry);
            carry = c;
        }
        if (carry) t[0] ^= 0x87;
    }
}

void CbcDecryptSector(const Aes& k, std::uint64_t byteOffset, std::uint8_t* buf, std::size_t len) {
    std::uint8_t iv[16] = {}, prev[16], cur[16];
    for (int i = 0; i < 8; ++i) iv[i] = static_cast<std::uint8_t>(byteOffset >> (8 * i));
    k.encrypt(iv, prev);
    for (std::size_t off = 0; off + 16 <= len; off += 16) {
        std::memcpy(cur, buf + off, 16);
        k.decrypt(cur, buf + off);
        for (int i = 0; i < 16; ++i) buf[off + i] ^= prev[i];
        std::memcpy(prev, cur, 16);
    }
}

namespace {
// Elephant-Diffusor (Windows Vista/7), Rückrichtung – wie im Linux-Treiber dm-crypt
void DiffuserADecrypt(std::uint32_t* d, int n) {
    for (int r = 0; r < 5; ++r) {
        int i1 = 0, i2 = n - 2, i3 = n - 5;
        while (i1 < n - 1) {
            d[i1] += d[i2] ^ Rotl(d[i3], 9);
            ++i1, ++i2, ++i3;
            if (i3 >= n) i3 -= n;
            d[i1] += d[i2] ^ d[i3];
            ++i1, ++i2, ++i3;
            if (i2 >= n) i2 -= n;
            d[i1] += d[i2] ^ Rotl(d[i3], 13);
            ++i1, ++i2, ++i3;
            d[i1] += d[i2] ^ d[i3];
            ++i1, ++i2, ++i3;
        }
    }
}
void DiffuserBDecrypt(std::uint32_t* d, int n) {
    for (int r = 0; r < 3; ++r) {
        int i1 = 0, i2 = 2, i3 = 5;
        while (i1 < n - 1) {
            d[i1] += d[i2] ^ d[i3];
            ++i1, ++i2, ++i3;
            d[i1] += d[i2] ^ Rotl(d[i3], 10);
            ++i1, ++i2, ++i3;
            if (i2 >= n) i2 -= n;
            d[i1] += d[i2] ^ d[i3];
            ++i1, ++i2, ++i3;
            if (i3 >= n) i3 -= n;
            d[i1] += d[i2] ^ Rotl(d[i3], 25);
            ++i1, ++i2, ++i3;
        }
    }
}
}  // namespace

void ElephantDecryptSector(const Aes& k, const Aes& diffuserKey, std::uint64_t byteOffset, std::uint8_t* buf,
                           std::size_t len) {
    CbcDecryptSector(k, byteOffset, buf, len);
    std::uint8_t ks[32], e[16] = {};
    for (int i = 0; i < 8; ++i) e[i] = static_cast<std::uint8_t>(byteOffset >> (8 * i));
    diffuserKey.encrypt(e, ks);
    e[15] = 0x80;
    diffuserKey.encrypt(e, ks + 16);
    const int n = static_cast<int>(len / 4);
    std::uint32_t words[1024];
    if (n > 1024) return;
    for (int i = 0; i < n; ++i) words[i] = Load(buf + 4 * i);
    DiffuserBDecrypt(words, n);
    DiffuserADecrypt(words, n);
    for (int i = 0; i < n; ++i) Store(buf + 4 * i, words[i]);
    for (std::size_t off = 0; off + 32 <= len; off += 32)
        for (int i = 0; i < 32; ++i) buf[off + i] ^= ks[i];
}

}  // namespace fsr

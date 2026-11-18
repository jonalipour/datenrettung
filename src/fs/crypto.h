// Kleine, eigenständige Kryptografie-Bausteine für das Entsperren von BitLocker:
// AES (128/256), SHA-256, AES-CCM (Schlüssel entpacken), AES-XTS und AES-CBC
// (Sektoren entschlüsseln) sowie den Elephant-Diffusor von Windows Vista/7.
// Nur Entschlüsseln – das Programm schreibt nie verschlüsselte Daten.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace fsr {

class Aes {
public:
    // Schlüssellänge 16 oder 32 Byte. false bei anderer Länge.
    bool setKey(const std::uint8_t* key, std::size_t len);
    void encrypt(const std::uint8_t in[16], std::uint8_t out[16]) const;
    void decrypt(const std::uint8_t in[16], std::uint8_t out[16]) const;
    bool ready() const { return rounds_ != 0; }

private:
    std::uint32_t ek_[60] = {}, dk_[60] = {};
    int rounds_ = 0;
};

struct Sha256 {
    Sha256();
    void update(const void* data, std::size_t len);
    void final(std::uint8_t out[32]);

private:
    void block(const std::uint8_t* p);
    std::uint32_t h_[8];
    std::uint8_t buf_[64];
    std::size_t used_ = 0;
    std::uint64_t total_ = 0;
};

// AES-CCM wie bei BitLocker: 12-Byte-Nonce, 16-Byte-Prüfsumme (MAC), keine Zusatzdaten.
// Entschlüsselt 'len' Bytes nach 'out' und prüft die Prüfsumme. false = falscher Schlüssel.
bool AesCcmDecrypt(const Aes& key, const std::uint8_t nonce[12], const std::uint8_t tag[16], const std::uint8_t* in,
                   std::size_t len, std::uint8_t* out);

// Ein Sektor (Länge Vielfaches von 16) an Ort und Stelle entschlüsseln.
// XTS: Tweak = Sektornummer. CBC: IV = AES(k, Byte-Position). Elephant: zusätzlich Diffusor.
void XtsDecryptSector(const Aes& data, const Aes& tweak, std::uint64_t sectorNumber, std::uint8_t* buf, std::size_t len);
void CbcDecryptSector(const Aes& k, std::uint64_t byteOffset, std::uint8_t* buf, std::size_t len);
void ElephantDecryptSector(const Aes& k, const Aes& diffuserKey, std::uint64_t byteOffset, std::uint8_t* buf,
                           std::size_t len);

}  // namespace fsr

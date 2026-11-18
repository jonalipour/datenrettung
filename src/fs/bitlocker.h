// BitLocker: verschlüsselte Laufwerke erkennen und mit dem Wiederherstellungsschlüssel
// (48 Ziffern) oder dem Kennwort entsperren.
//
// Das Abbild bleibt immer verschlüsselt – entschlüsselt wird nur beim Lesen im Speicher.
// Für Windows-7- bis Windows-11-Laufwerke (AES-CBC mit/ohne Elephant, AES-XTS,
// 128 und 256 Bit, auch "BitLocker To Go" auf USB-Sticks).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "catalog.h"
#include "crypto.h"

namespace fsr {

struct BitLockerProtector {
    std::uint16_t type = 0;
    std::string id;          // Schlüssel-ID wie in Windows/Microsoft-Konto, z.B. "3FD763F9-74C7-4E90-8FA2-1F6A2E2B4E0C"  // 0x0000 Klartext-Schlüssel (angehalten), 0x0100 TPM, 0x0800 Wiederherstellungsschlüssel, 0x2000 Kennwort ...
    std::uint8_t salt[16] = {};
    std::uint8_t nonce[12] = {}, tag[16] = {};
    std::vector<std::uint8_t> encKey;    // AES-CCM-verschlüsselter Volume Master Key
    std::vector<std::uint8_t> clearKey;  // nur bei angehaltenem BitLocker
};

struct BitLockerInfo {
    i64 volOffset = 0;            // Lage auf dem Datenträger
    i64 volumeSize = 0;           // Größe laut BitLocker
    std::uint32_t sectorSize = 512;
    bool togo = false;            // BitLocker To Go (USB-Stick, FAT-Kopf)
    std::uint16_t method = 0;     // 0x8000..0x8005
    std::uint16_t state = 0;      // 4 = vollständig verschlüsselt
    i64 meta[3] = {};             // Verwaltungsblöcke (relativ zum Volume)
    i64 hdrOffset = 0, hdrSize = 0;  // dorthin ausgelagerter Anfang des Dateisystems
    i64 encryptedSize = 0;        // bei halb verschlüsselten Laufwerken: verschlüsselter Teil
    i64 originalStart = 0;        // Partitionsbeginn laut Bootsektor (in Bytes, 0 = unbekannt)
    std::string guid;             // Kennung des Laufwerks
    std::string description;      // z.B. "DESKTOP-ABC D: 12.03.2023"
    std::vector<BitLockerProtector> protectors;
    std::uint8_t fvekNonce[12] = {}, fvekTag[16] = {};
    std::vector<std::uint8_t> fvekEnc;

    bool hasProtector(std::uint16_t t) const;
    std::vector<std::string> recoveryKeyIds() const;  // IDs der Wiederherstellungsschlüssel
    std::string methodName() const;  // "AES-XTS 128 Bit" ...
};

// Liest den BitLocker-Kopf eines Volumes. false + Begründung, wenn er unbrauchbar ist.
bool ReadBitLockerInfo(Source& disk, i64 volOffset, BitLockerInfo& info, std::string* why);

// Erkennt den Bootsektor eines BitLocker-Volumes (normal oder To Go).
bool IsBitLockerBootSector(const std::uint8_t* sector512);

struct BitLockerKey {
    BitLockerInfo info;
    Aes k1, k2;  // Daten-Schlüssel; Tweak- (XTS) bzw. Diffusor-Schlüssel (Elephant)
    bool fitted = false;  // Größe am entschlüsselten Dateisystem geprüft
};

// Entsperrt mit Wiederherstellungsschlüssel (48 Ziffern, Bindestriche/Leerzeichen egal)
// oder Kennwort. secret leer = nur Klartext-Schlüssel (angehaltenes BitLocker) probieren.
std::shared_ptr<BitLockerKey> UnlockBitLocker(const BitLockerInfo& info, const std::string& secretUtf8, std::string* why);

// Setzt die Volume-Größe auf die des entschlüsselten Dateisystems, wenn die BitLocker-Angabe
// größer ist (veraltet nach Verkleinern der Partition – sonst würde die Nachbar-Partition verdeckt).
void FitBitLockerKey(Source& disk, BitLockerKey& key);
// UnlockBitLocker + FitBitLockerKey
std::shared_ptr<BitLockerKey> UnlockAndFit(Source& disk, const BitLockerInfo& info, const std::string& secret,
                                           std::string* why);

// Prüft, ob die Eingabe wie ein Wiederherstellungsschlüssel aussieht (48 Ziffern, Blöcke durch 11 teilbar).
bool ParseRecoveryKey(const std::string& text, std::uint8_t out16[16]);

// ---- Schlüsselbund (prozessweit, threadsicher)
// Entsperrte Volumes werden beim Lesen automatisch entschlüsselt (siehe DecryptSource).
void AddBitLockerKey(std::shared_ptr<const BitLockerKey> key);
std::vector<std::shared_ptr<const BitLockerKey>> BitLockerKeys();
// Eingegebene Schlüssel/Kennwörter, die ScanDisk bei gesperrten Volumes selbst ausprobiert
void AddBitLockerSecret(const std::string& secretUtf8);
std::vector<std::string> BitLockerSecrets();

// Liest von 'base' und entschlüsselt dabei alle Bereiche entsperrter BitLocker-Volumes.
// Ohne entsperrte Volumes reicht sie die Daten unverändert durch.
class DecryptSource : public Source {
public:
    // keepZeroSectors: Sektoren aus lauter Nullen (ungelesen/nie beschrieben) nicht "entschlüsseln",
    // sondern als Nullen liefern. Nur für den Vergleich mit anderen Werkzeugen abschalten.
    explicit DecryptSource(Source& base, bool keepZeroSectors = true);
    DecryptSource(Source& base, std::vector<std::shared_ptr<const BitLockerKey>> keys);
    i64 read(i64 off, void* buf, std::size_t len) override;
    i64 size() const override { return base_.size(); }
    bool active() const { return !keys_.empty(); }

private:
    i64 readVolume(const BitLockerKey& k, i64 rel, std::uint8_t* buf, std::size_t len);
    Source& base_;
    std::vector<std::shared_ptr<const BitLockerKey>> keys_;
    bool keepZero_;
};

// Entschlüsselnde Sicht auf eine Quelle – nur wenn nötig und nie doppelt.
class DecryptView {
public:
    explicit DecryptView(Source& s) : raw_(s) {
        if (!dynamic_cast<DecryptSource*>(&s)) {
            own_.reset(new DecryptSource(s));
            if (!own_->active()) own_.reset();
        }
    }
    Source& source() { return own_ ? static_cast<Source&>(*own_) : raw_; }

private:
    Source& raw_;
    std::unique_ptr<DecryptSource> own_;
};

}  // namespace fsr

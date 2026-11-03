#pragma once
#include "uds/UdsClient.h"
#include <vector>
#include <string>
#include <cstdint>
#include <atomic>
#include <functional>

// Read-only IC204 operations: EEPROM backup and base/signature verification.
// No service writes anywhere in this class.
class Ic204Backup {
public:
    static constexpr uint32_t kBase      = 0x10000000; // mirror addressing base
    static constexpr int      kEepromSize = 16384;      // 16 KB
    static constexpr uint32_t kSigOffset  = 0x01C0;     // signature window
    static constexpr uint32_t kCodingOff  = 0x01D0;     // AMG coding window
    static constexpr uint32_t kPreheatOff = 0x0260;     // "diesel preheat" region (read-only study)
    static constexpr int      kPreheatLen = 16;         // bytes to sample at 0x0260
    static constexpr int      kLampLen    = 10;         // the lamp window the app writes (0x0269 = byte 9)
    static constexpr int      kChunk      = 16;         // granularity of the protection map

    // Result of a full read. Some IC204 ranges are refused without SecurityAccess
    // (7F 23 33); those are mapped and skipped rather than failing the backup.
    struct Dump {
        std::vector<uint8_t> data;      // kEepromSize bytes; unread chunks are 00
        std::vector<bool>    readable;  // one flag per kChunk-byte chunk
        bool empty() const { return data.empty(); }
        bool complete() const;
        bool covers(int offset, int length) const;   // were these bytes actually read?
        int  protectedBytes() const;
        // [start, end) byte ranges that could not be read
        std::vector<std::pair<int, int>> protectedRanges() const;
    };

    explicit Ic204Backup(UdsClient& uds) : uds_(uds) {}

    // Verify the cluster base by reading 0x1C0: expect 0x09 followed by 15x 0xFF.
    // Returns true if the signature matches (confirms we are talking to IC204
    // on the expected addressing).
    bool verifySignature();

    // Read `length` bytes at absolute offset using ReadMemoryByAddress.
    // Returns empty on failure. Read-only.
    std::vector<uint8_t> readBytes(uint32_t offset, uint8_t length);

    // Probe the largest block size the ECU will serve (240..16), at the
    // signature offset, which is known to be readable.
    int probeBlockSize();

    // Negative response code of the most recent read (0 if it succeeded or
    // there was no answer). 0x33 = securityAccessDenied.
    uint8_t lastNrc() const { return lastNrc_; }

    // Full 16 KB dump, read twice and compared (protected ranges are skipped
    // and recorded in Dump::readable). `progress(done,total)` is called as it
    // advances; `cancel` is polled to allow the UI to stop. Returns an empty Dump
    // if aborted, failed, mismatched, or nothing at all was readable.
    // Periodically sends TesterPresent to hold the session.
    Dump fullRead(std::function<void(int,int)> progress, const std::atomic<bool>& cancel);

    // Save a dump to disk with a timestamped name under `dir`. A partial dump is
    // named ..._PARTIAL.bin and gets a ..._PARTIAL.txt listing the ranges that
    // were not read. Returns the .bin path, or empty on error.
    static std::string saveDump(const Dump& dump,
                                const std::string& dir,
                                const std::string& swTag);

private:
    // Every read goes through here: refuses anything outside the 16 KB window.
    UdsClient::Response readMem(uint32_t offset, int length);
    std::vector<uint8_t> readBlockWithFallback(uint32_t offset, int want);
    // Read [off, off+want) into the dump (pass 0) or compare against it
    // (verify). Returns false on a hard failure or a mismatch.
    bool readRange(uint32_t off, int want, Dump& d, bool verify);
    UdsClient& uds_;
    uint8_t    lastNrc_ = 0;
};

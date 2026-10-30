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

    explicit Ic204Backup(UdsClient& uds) : uds_(uds) {}

    // Verify the cluster base by reading 0x1C0: expect 0x09 followed by 15x 0xFF.
    // Returns true if the signature matches (confirms we are talking to IC204
    // on the expected addressing).
    bool verifySignature();

    // Read `length` bytes at absolute offset using ReadMemoryByAddress.
    // Returns empty on failure. Read-only.
    std::vector<uint8_t> readBytes(uint32_t offset, uint8_t length);

    // Probe the largest block size the ECU will serve (240..16).
    int probeBlockSize();

    // Negative response code of the most recent read (0 if it succeeded or
    // there was no answer). 0x33 = securityAccessDenied.
    uint8_t lastNrc() const { return lastNrc_; }

    // Full 16 KB dump, read twice and compared. `progress(done,total)` is called
    // as it advances; `cancel` is polled to allow the UI to stop. Returns the full
    // buffer, or empty if aborted/failed/mismatched. Periodically sends
    // TesterPresent to hold the session.
    std::vector<uint8_t> fullRead(std::function<void(int,int)> progress,
                                  const std::atomic<bool>& cancel);

    // Save a dump to disk with a timestamped name under `dir`. Returns the path,
    // or empty on error.
    static std::string saveDump(const std::vector<uint8_t>& data,
                                const std::string& dir,
                                const std::string& swTag);

private:
    // Every read goes through here: refuses anything outside the 16 KB window.
    UdsClient::Response readMem(uint32_t offset, int length);
    std::vector<uint8_t> readBlockWithFallback(uint32_t offset, int want);
    UdsClient& uds_;
    uint8_t    lastNrc_ = 0;
};

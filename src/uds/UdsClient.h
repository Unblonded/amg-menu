#pragma once
#include "transport/ITransport.h"
#include "uds/SeedKeyProvider.h"
#include <array>
#include <vector>
#include <cstdint>
#include <string>
#include <optional>

// UDS (ISO 14229) helper over an ELM327 pipe. Implements only the services this
// read-only tool needs:
//   0x10 DiagnosticSessionControl   (enter extended session)
//   0x22 ReadDataByIdentifier       (SW identification DIDs)
//   0x23 ReadMemoryByAddress        (EEPROM backup + coding probe)
//   0x27 SecurityAccess             (seed/key handshake — key via provider)
//   0x3E TesterPresent              (keep-alive)
//   0x3D WriteMemoryByAddress       (coding window only; off unless enabled)
//   0x11 ECUReset                   (hard reset, once, only after a write)
//
// WriteMemoryByAddress is restricted to the 9-byte AMG coding window by the
// transport wire gate; there is no WriteDataByIdentifier.
class UdsClient {
public:
    UdsClient() = default;
    void setTransport(ITransport* t) { t_ = t; }
    bool hasTransport() const { return t_ != nullptr; }

    struct Response {
        bool                 ok = false;       // positive response
        uint8_t              sid = 0;          // responded service id (req|0x40) or 0x7F
        uint8_t              nrc = 0;          // negative response code if !ok
        std::vector<uint8_t> data;            // payload after the SID
        std::string note;
    };

    void setSeedKeyProvider(ISeedKeyProvider* p) { provider_ = p; }

    // Keeps the key lockout in a file, so restarting the app can't clear it.
    void setLockoutFile(const std::string& path);

    // --- services ---
    bool enterExtendedSession();
    // Back to the default session; the cluster re-locks SecurityAccess.
    void enterDefaultSession();
    Response readDataByIdentifier(uint16_t did);
    // ReadMemoryByAddress using ELM physical addressing: alfid high nibble =
    // addr length, low nibble = size length. Here 4-byte addr, 1-byte size.
    Response readMemoryByAddress(uint32_t address, uint8_t length);
    // WriteMemoryByAddress (0x3D). Only ever used for the 9-byte coding window;
    // the transport refuses any other address/length even with writes enabled.
    // Expects positive response 0x7D.
    Response writeMemoryByAddress(uint32_t address, const std::vector<uint8_t>& data);
    // See ITransport::allowExactValueOnce.
    void     allowExactValueOnce(const std::array<uint8_t, 9>& value) {
        if (t_) t_->allowExactValueOnce(value);
    }
    // See ITransport::allowLampValueOnce (the 10-byte 0x0260 lamp window).
    void     allowLampValueOnce(const std::array<uint8_t, 10>& value) {
        if (t_) t_->allowLampValueOnce(value);
    }
    // ECUReset, hard (11 01). The transport refuses it unless a write has gone
    // out since writing was enabled. Never retried. A cluster may restart without
    // answering, so "no response" here doesn't mean it didn't happen.
    Response ecuHardReset();
    void     testerPresent();

    // Full SecurityAccess for one level pair (seedSub e.g. 0x09, keySub 0x0A).
    // Uses the provider to turn the seed into a key. Returns true if unlocked.
    // An all-zero seed means "already unlocked": no key is sent. After any key
    // that wasn't accepted, including one that got no answer, further attempts
    // are refused for kKeyLockoutMs so repeated wrong keys can't run up the
    // cluster's failed-attempt counter. A key that can't be right (all one byte,
    // or the one just used, against a new seed) is never sent. TesterPresent keeps
    // the session open while the provider works, however long it takes.
    bool securityAccess(uint8_t seedSub, uint8_t keySub, int providerLevel,
                        const std::string& sw);

    static std::string nrcName(uint8_t nrc);

private:
    Response transact(const std::string& hexPdu, int timeoutMs = 2000);
    void     startKeyLockout();

    static constexpr long long kKeyLockoutMs = 10 * 60 * 1000;
    static constexpr int       kKeepAliveMs  = 2000;

    ITransport*        t_        = nullptr;
    ISeedKeyProvider*  provider_ = nullptr;
    long long          keyLockoutUntilMs_ = 0;    // wall clock: survives a restart
    std::string        lockoutFile_;
    std::optional<std::array<uint8_t, 8>> lastSeed_, lastKey_;
};

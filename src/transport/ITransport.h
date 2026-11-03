#pragma once
#include "flow/ClusterVariants.h"
#include <algorithm>
#include <array>
#include <vector>
#include <string>
#include <cstdint>
#include <optional>

// Abstraction over a diagnostic adapter. A transport takes a raw UDS service
// request as a hex string (e.g. "2314100001D009") and returns the assembled
// response bytes ([SID, data...]) with the CAN / ISO-TP wrapper already removed.
// Empty vector means no/!invalid response.
//
// Two implementations exist: Elm327 (AT-command ELM clones) and OpenPort
// (Tactrix OpenPort 2.0, native "ar" protocol). UdsClient talks only to this.
class ITransport {
public:
    virtual ~ITransport() = default;

    // Writing is OFF unless the operator turns it on for one write. Even then,
    // only the 9-byte coding write passes the wire gate below, and only
    // kWriteBudget times. Disconnect and every reconnect start with writes off.
    void setWritesEnabled(bool on) {
        writesEnabled_ = on;
        writesLeft_    = on ? kWriteBudget : 0;
        resetArmed_    = false;
        exactValue_.reset();
        lampValue_.reset();
    }
    // Lets one specific value through the next write, for putting a cluster's own
    // original bytes back when they aren't in the preset table. Without this the
    // guard against unknown values would block the repair of a failed write.
    void allowExactValueOnce(const std::array<uint8_t, 9>& value) {
        if (writesEnabled_) exactValue_ = value;
    }
    // Same escape hatch for the 10-byte lamp window at 0x0260 (0x0269 selector).
    // There is no preset table for that window, so a lamp write is allowed ONLY
    // when it exactly matches a value the flow armed here first: the flow is the
    // policy (it validates the selector and preserves bytes 0-8), the wire just
    // refuses anything it did not arm.
    void allowLampValueOnce(const std::array<uint8_t, 10>& value) {
        if (writesEnabled_) lampValue_ = value;
    }
    // The one reset this tool can send: a hard reset (11 01), once, armed only
    // after a write has really gone out while writing is enabled.
    void armReset() { resetArmed_ = writesEnabled_ && writesLeft_ < kWriteBudget; }
    bool writesEnabled() const { return writesEnabled_; }
    virtual std::vector<uint8_t> request(const std::string& hexPdu, int timeoutMs = 2000) = 0;
    virtual bool isConnected() const = 0;
    virtual void disconnect() = 0;
    virtual const char* name() const = 0;

    // Volts at OBD pin 16 (the car battery), measured by the adapter itself:
    // nothing is sent on the car's bus. Thread-safe against request().
    // nullopt if the adapter didn't answer.
    virtual std::optional<double> batteryVoltage() = 0;

    // True only while this transport addresses the cluster itself. The CAN ids
    // are editable for reads, but a write never goes to any other module.
    virtual bool targetsCluster() const = 0;
    // False for an adapter that can't be trusted to send a write intact.
    virtual bool supportsWrite() const { return true; }

    static constexpr int      kClusterTxId = 0x60A;
    static constexpr int      kClusterRxId = 0x481;
    static constexpr uint32_t kEepromBase  = 0x10000000u;
    static constexpr uint32_t kEepromSize  = 16384u;

    // READ-ONLY allowlist shared by every transport, as exact PDU shapes rather
    // than service ids: session control (default/extended), ReadDataByIdentifier,
    // ReadMemoryByAddress inside the 16 KB EEPROM window, the two SecurityAccess
    // levels this tool uses, and TesterPresent. Anything else is refused.
    static bool isAllowedReadOnly(const std::vector<uint8_t>& pdu) {
        if (pdu.empty()) return false;
        switch (pdu[0]) {
            case 0x10:
                return pdu.size() == 2 && (pdu[1] == 0x01 || pdu[1] == 0x03);
            case 0x22:
                return pdu.size() == 3;
            case 0x23: {
                if (pdu.size() != 7 || pdu[1] != 0x14 || pdu[6] == 0) return false;
                uint32_t addr = beAddr(pdu);
                return addr >= kEepromBase && addr - kEepromBase < kEepromSize &&
                       addr - kEepromBase + pdu[6] <= kEepromSize;
            }
            case 0x27:
                if (pdu.size() == 2)  return pdu[1] == 0x09 || pdu[1] == 0x0D;  // seed
                if (pdu.size() == 10) return pdu[1] == 0x0A || pdu[1] == 0x0E;  // key
                return false;
            case 0x3E:
                return pdu.size() == 2 && pdu[1] == 0x00;
            default:
                return false;
        }
    }

    // The ONE write this tool can ever emit, and only when the operator has
    // explicitly enabled writing: WriteMemoryByAddress of exactly the 9-byte AMG
    // coding window. alfid 0x14 (4-byte address, 1-byte length), address exactly
    // 0x100001D0 (kBase 0x10000000 + coding offset 0x01D0), length exactly 9, so
    // the PDU is "3D 14 10 00 01 D0 09" + 9 data bytes = 16 bytes. The data must
    // be a value this tool understands (cleared or a known preset). Any other
    // address, length, value or service is refused at the wire even with writes
    // on. Kept here, next to the read allowlist, so the whole wire policy is in
    // one place; the Ic204 coding offset mirrors these values.
    static constexpr uint32_t kCodingWriteAddr = 0x100001D0u;
    static constexpr int      kCodingWriteLen  = 9;
    // One write, plus two attempts at putting the old bytes back. Nothing in the
    // app needs more, so a bug can't loop on the EEPROM.
    static constexpr int      kWriteBudget     = 3;
    static bool isCodingWriteShape(const std::vector<uint8_t>& pdu) {
        if (pdu.size() != 7 + (size_t)kCodingWriteLen) return false;
        if (pdu[0] != 0x3D || pdu[1] != 0x14) return false;
        return beAddr(pdu) == kCodingWriteAddr && pdu[6] == (uint8_t)kCodingWriteLen;
    }
    static std::array<uint8_t, 9> codingValue(const std::vector<uint8_t>& pdu) {
        std::array<uint8_t, 9> value{};
        std::copy(pdu.begin() + 7, pdu.end(), value.begin());
        return value;
    }
    static bool isAllowedCodingWrite(const std::vector<uint8_t>& pdu) {
        return isCodingWriteShape(pdu) && variants::isRecognized(codingValue(pdu));
    }

    // The SECOND write this tool can emit: the 10-byte "lamp" window at 0x0260
    // (its 10th byte, 0x0269, selects the preheat/CNG/ESP lamp layout). alfid
    // 0x14, address exactly 0x10000260, length exactly 10, so the PDU is
    // "3D 14 10 00 02 60 0A" + 10 data bytes = 17 bytes. Unlike the coding window
    // there is no value table; a lamp write passes only if its 10 bytes exactly
    // match a value armed via allowLampValueOnce(), which the flow sets to the
    // read-back current bytes with only 0x0269 changed to a vetted selector.
    static constexpr uint32_t kLampWriteAddr = 0x10000260u;
    static constexpr int      kLampWriteLen  = 10;
    static bool isLampWriteShape(const std::vector<uint8_t>& pdu) {
        if (pdu.size() != 7 + (size_t)kLampWriteLen) return false;
        if (pdu[0] != 0x3D || pdu[1] != 0x14) return false;
        return beAddr(pdu) == kLampWriteAddr && pdu[6] == (uint8_t)kLampWriteLen;
    }
    static std::array<uint8_t, 10> lampValue(const std::vector<uint8_t>& pdu) {
        std::array<uint8_t, 10> value{};
        std::copy(pdu.begin() + 7, pdu.end(), value.begin());
        return value;
    }
    // The lamp selector values the flow is allowed to write forward (0x0269):
    // 0x12 (3-pot ESP/brightness), 0x60 (preheat), 0x82 (CNG), 0x20 (stock). A
    // rollback writes the exact bytes read back, so it isn't bound by this set.
    static bool isAllowedLampSelector(uint8_t b) {
        return b == 0x12 || b == 0x20 || b == 0x60 || b == 0x82;
    }

    // Single gate every transport calls right before putting a PDU on the bus.
    // A passing write spends one unit of the budget.
    bool gate(const std::vector<uint8_t>& pdu) {
        // Unlock requests are only ever for the cluster: another module has its
        // own failed-attempt counter, which this tool must not touch.
        if (!pdu.empty() && pdu[0] == 0x27 && !targetsCluster()) return false;
        if (isAllowedReadOnly(pdu)) return true;
        if (pdu.size() == 2 && pdu[0] == 0x11 && pdu[1] == 0x01) {
            bool ok = resetArmed_ && targetsCluster() && supportsWrite();
            resetArmed_ = false;
            return ok;
        }
        if (!writesEnabled_ || writesLeft_ <= 0 || !targetsCluster() || !supportsWrite())
            return false;
        // The 9-byte coding window: a known preset / cleared, or an armed exact value.
        if (isCodingWriteShape(pdu)) {
            bool exact = exactValue_ && *exactValue_ == codingValue(pdu);
            exactValue_.reset();
            if (!exact && !isAllowedCodingWrite(pdu)) return false;
            --writesLeft_;
            return true;
        }
        // The 10-byte lamp window: only a value the flow armed here (arm-once).
        if (isLampWriteShape(pdu)) {
            bool exact = lampValue_ && *lampValue_ == lampValue(pdu);
            lampValue_.reset();
            if (!exact) return false;
            --writesLeft_;
            return true;
        }
        return false;
    }

protected:
    bool writesEnabled_ = false;
    int  writesLeft_    = 0;
    bool resetArmed_    = false;
    std::optional<std::array<uint8_t, 9>>  exactValue_;
    std::optional<std::array<uint8_t, 10>> lampValue_;

private:
    static uint32_t beAddr(const std::vector<uint8_t>& pdu) {
        return ((uint32_t)pdu[2] << 24) | ((uint32_t)pdu[3] << 16) |
               ((uint32_t)pdu[4] << 8)  |  (uint32_t)pdu[5];
    }
};

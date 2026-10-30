#include "uds/UdsClient.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <cstdio>

std::string UdsClient::nrcName(uint8_t nrc) {
    switch (nrc) {
        case 0x10: return "generalReject";
        case 0x11: return "serviceNotSupported";
        case 0x22: return "conditionsNotCorrect";
        case 0x24: return "requestSequenceError";
        case 0x31: return "requestOutOfRange";
        case 0x33: return "securityAccessDenied";
        case 0x35: return "invalidKey";
        case 0x36: return "exceedNumberOfAttempts";
        case 0x37: return "requiredTimeDelayNotExpired";
        case 0x78: return "responsePending";
        default:   return "nrc";
    }
}

UdsClient::Response UdsClient::transact(const std::string& hexPdu, int timeoutMs) {
    Response r;
    if (!t_) { r.note = "no transport"; return r; }
    auto bytes = t_->request(hexPdu, timeoutMs);     // transports handle 0x78 pending
    if (bytes.empty()) { r.note = "no response"; return r; }
    r.sid = bytes[0];
    if (bytes[0] == 0x7F) {
        r.ok  = false;
        r.nrc = bytes.size() > 2 ? bytes[2] : 0;
        r.note = nrcName(r.nrc);
        return r;
    }
    r.ok = true;
    r.data.assign(bytes.begin() + 1, bytes.end());
    return r;
}

bool UdsClient::enterExtendedSession() {
    auto r = transact("1003");
    if (r.ok && r.sid == 0x50) { Log::instance().good("Extended session (50 03)."); return true; }
    Log::instance().warn("Extended session request not granted — continuing.");
    return false;
}

UdsClient::Response UdsClient::readDataByIdentifier(uint16_t did) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "22%04X", did);
    return transact(buf);
}

UdsClient::Response UdsClient::readMemoryByAddress(uint32_t address, uint8_t length) {
    // alfid 0x14 -> address is 4 bytes, size field is 1 byte.
    char buf[24];
    std::snprintf(buf, sizeof(buf), "2314%08X%02X", address, length);
    auto r = transact(buf);
    if (r.ok && r.sid != 0x63) { r.ok = false; r.note = "unexpected sid"; }
    return r;
}

void UdsClient::testerPresent() {
    if (t_) t_->request("3E00", 600);
}

bool UdsClient::securityAccess(uint8_t seedSub, uint8_t keySub, int providerLevel,
                               const std::string& sw) {
    if (!provider_) {
        Log::instance().error("SecurityAccess: no seed/key provider configured. "
                              "Register one (or use manual key entry) to unlock reads.");
        return false;
    }
    char req[8];
    std::snprintf(req, sizeof(req), "27%02X", seedSub);
    auto sr = transact(req);
    if (!sr.ok || sr.sid != 0x67 || sr.data.size() < 1 + 8 ||
        sr.data[0] != seedSub) {
        Log::instance().error("SecurityAccess: unexpected seed response.");
        return false;
    }
    SeedKeyRequest kr;
    kr.level = providerLevel;
    kr.sw    = sw;
    for (int i = 0; i < 8; ++i) kr.seed[i] = sr.data[1 + i];
    Log::instance().info("  seed = " + hexu::toHex(std::vector<uint8_t>(kr.seed.begin(), kr.seed.end())));

    auto key = provider_->computeKey(kr);
    if (!key) {
        Log::instance().warn("SecurityAccess: key not provided — unlock aborted.");
        return false;
    }
    std::string pdu;
    { char b[8]; std::snprintf(b, sizeof(b), "27%02X", keySub); pdu = b; }
    pdu += hexu::toHex(std::vector<uint8_t>(key->begin(), key->end()), false);
    auto kresp = transact(pdu);
    if (kresp.ok && kresp.sid == 0x67 && !kresp.data.empty() && kresp.data[0] == keySub) {
        Log::instance().good("  unlocked (67 " + hexu::toHex(std::vector<uint8_t>{keySub}, false) + ").");
        return true;
    }
    if (!kresp.ok)
        Log::instance().error("  key rejected (7F 27 " +
                              hexu::toHex(std::vector<uint8_t>{kresp.nrc}, false) + " " +
                              nrcName(kresp.nrc) + ").");
    return false;
}

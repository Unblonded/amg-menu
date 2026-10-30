#include "uds/UdsClient.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <algorithm>
#include <cstdio>
#include <chrono>
#include <fstream>
#include <future>

static long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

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
    // An answer to some other request (a late reply) must not pass for this one.
    auto req = hexu::fromHex(hexPdu);
    uint8_t reqSid = req.empty() ? 0 : req[0];
    r.sid = bytes[0];
    if (bytes[0] == 0x7F) {
        r.ok = false;
        if (bytes.size() < 3 || bytes[1] != reqSid) { r.note = "stale negative response"; return r; }
        r.nrc = bytes[2];
        r.note = nrcName(r.nrc);
        return r;
    }
    if (bytes[0] != (uint8_t)(reqSid + 0x40)) { r.note = "unexpected sid"; return r; }
    r.ok = true;
    r.data.assign(bytes.begin() + 1, bytes.end());
    return r;
}

void UdsClient::setLockoutFile(const std::string& path) {
    lockoutFile_ = path;
    std::ifstream in(path);
    long long until = 0;
    if (in >> until) keyLockoutUntilMs_ = std::min(until, nowMs() + kKeyLockoutMs);
}

void UdsClient::startKeyLockout() {
    keyLockoutUntilMs_ = nowMs() + kKeyLockoutMs;
    Log::instance().warn("  Further unlock attempts are blocked for 10 min. Double-check "
                         "the key and the level before trying again.");
    if (lockoutFile_.empty()) return;
    std::ofstream out(lockoutFile_, std::ios::trunc);
    out << keyLockoutUntilMs_ << "\n";
    out.close();
    if (!out) Log::instance().warn("  Could not save the lockout; it ends if the app is closed.");
}

bool UdsClient::enterExtendedSession() {
    auto r = transact("1003");
    if (r.ok && r.sid == 0x50 && !r.data.empty() && r.data[0] == 0x03) {
        Log::instance().good("Extended session (50 03).");
        return true;
    }
    Log::instance().warn("Extended session request not granted - continuing.");
    return false;
}

void UdsClient::enterDefaultSession() {
    auto r = transact("1001", 1000);
    if (r.ok && r.sid == 0x50) Log::instance().info("Default session (50 01) - cluster re-locked.");
}

UdsClient::Response UdsClient::readDataByIdentifier(uint16_t did) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "22%04X", did);
    auto r = transact(buf);
    // The reply echoes the DID; another DID's late reply isn't this answer.
    if (r.ok && (r.data.size() < 2 || r.data[0] != (did >> 8) || r.data[1] != (did & 0xFF))) {
        r.ok = false;
        r.note = "wrong DID echoed";
    }
    return r;
}

UdsClient::Response UdsClient::readMemoryByAddress(uint32_t address, uint8_t length) {
    // alfid 0x14 -> address is 4 bytes, size field is 1 byte.
    char buf[24];
    std::snprintf(buf, sizeof(buf), "2314%08X%02X", address, length);
    auto r = transact(buf);
    if (r.ok && r.sid != 0x63) { r.ok = false; r.note = "unexpected sid"; }
    return r;
}

UdsClient::Response UdsClient::writeMemoryByAddress(uint32_t address,
                                                    const std::vector<uint8_t>& data) {
    // alfid 0x14 -> 4-byte address, 1-byte length: "3D14<addr><len><data>".
    // The transport's wire gate independently refuses anything but the 9-byte
    // coding window, so a wrong address here cannot reach the bus.
    if (data.empty() || data.size() > 255) { Response r; r.note = "bad write length"; return r; }
    char hdr[24];
    std::snprintf(hdr, sizeof(hdr), "3D14%08X%02X", address, (unsigned)data.size());
    std::string pdu = hdr;
    pdu += hexu::toHex(data, false);
    auto r = transact(pdu, 8000);                 // IC204 write wants a long timeout (7D)
    if (r.ok && r.sid != 0x7D) { r.ok = false; r.note = "unexpected sid"; }
    return r;
}

UdsClient::Response UdsClient::ecuHardReset() {
    if (t_) t_->armReset();
    return transact("1101", 3000);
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
    long long now = nowMs();
    if (now < keyLockoutUntilMs_) {
        long long mins = (keyLockoutUntilMs_ - now + 59999) / 60000;
        Log::instance().error("SecurityAccess: a key was rejected recently. Unlock is blocked for "
                              "another " + std::to_string(mins) + " min so the cluster's "
                              "failed-attempt counter isn't pushed further.");
        return false;
    }
    char req[8];
    std::snprintf(req, sizeof(req), "27%02X", seedSub);
    auto sr = transact(req);
    if (!sr.ok) {
        Log::instance().error("SecurityAccess: seed refused (" + sr.note + ")." +
                              (sr.nrc == 0x37 ? " The cluster wants a delay - wait ~10 min "
                                                "with ignition on, then retry." : ""));
        if (sr.nrc == 0x36 || sr.nrc == 0x37) startKeyLockout();
        return false;
    }
    if (sr.sid != 0x67 || sr.data.size() != 1 + 8 || sr.data[0] != seedSub) {
        Log::instance().error("SecurityAccess: unexpected seed response.");
        return false;
    }
    SeedKeyRequest kr;
    kr.level = providerLevel;
    kr.sw    = sw;
    bool zeroSeed = true, ffSeed = true;
    for (int i = 0; i < 8; ++i) {
        kr.seed[i] = sr.data[1 + i];
        if (kr.seed[i])         zeroSeed = false;
        if (kr.seed[i] != 0xFF) ffSeed   = false;
    }
    if (ffSeed) {                         // not a real challenge: no key can answer it
        Log::instance().error("SecurityAccess: the cluster gave an invalid seed - no key sent.");
        return false;
    }
    if (zeroSeed) {                       // ISO 14229: level already unlocked
        Log::instance().good("  seed is all zero - already unlocked, no key sent.");
        return true;
    }
    Log::instance().info("  seed = " + hexu::toHex(std::vector<uint8_t>(kr.seed.begin(), kr.seed.end())));

    // Computing or pasting a key outlasts the cluster's ~5 s session timeout. If
    // the session dropped meanwhile, the key would be refused and could count.
    auto pending = std::async(std::launch::async, [&] { return provider_->computeKey(kr); });
    while (pending.wait_for(std::chrono::milliseconds(kKeepAliveMs)) != std::future_status::ready)
        testerPresent();
    auto key = pending.get();
    if (!key) {
        Log::instance().warn("SecurityAccess: key not provided - unlock aborted.");
        return false;
    }
    if (std::all_of(key->begin(), key->end(), [&](uint8_t b) { return b == (*key)[0]; })) {
        Log::instance().error("SecurityAccess: that key is all one byte, so it can't be right - "
                              "not sent.");
        return false;
    }
    if (lastKey_ && *lastKey_ == *key && lastSeed_ != kr.seed) {
        Log::instance().error("SecurityAccess: that's the key from the last seed (still on the "
                              "clipboard?) - not sent.");
        return false;
    }
    lastSeed_ = kr.seed;
    lastKey_  = key;
    std::string pdu;
    { char b[8]; std::snprintf(b, sizeof(b), "27%02X", keySub); pdu = b; }
    pdu += hexu::toHex(std::vector<uint8_t>(key->begin(), key->end()), false);
    auto kresp = transact(pdu);
    if (kresp.ok && kresp.sid == 0x67 && !kresp.data.empty() && kresp.data[0] == keySub) {
        Log::instance().good("  unlocked (67 " + hexu::toHex(std::vector<uint8_t>{keySub}, false) + ").");
        return true;
    }
    // Rejected or unanswered: the cluster may have counted this as a failed
    // attempt either way, so don't let another key follow it straight away.
    if (kresp.nrc)
        Log::instance().error("  key rejected (7F 27 " +
                              hexu::toHex(std::vector<uint8_t>{kresp.nrc}, false) + " " +
                              nrcName(kresp.nrc) + ").");
    else
        Log::instance().error("  key not confirmed (" + (kresp.note.empty() ? std::string("bad reply")
                                                                           : kresp.note) + ").");
    startKeyLockout();
    return false;
}

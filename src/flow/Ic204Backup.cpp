#include "flow/Ic204Backup.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <fstream>
#include <ctime>
#include <cstdio>
#include <algorithm>

UdsClient::Response Ic204Backup::readMem(uint32_t offset, int length) {
    if (length < 1 || length > 255 || offset + (uint32_t)length > (uint32_t)kEepromSize) {
        char b[80];
        std::snprintf(b, sizeof(b), "Refusing read outside EEPROM window (0x%04X, %d bytes).",
                      offset, length);
        Log::instance().error(b);
        UdsClient::Response r; r.note = "out of window";
        return r;
    }
    auto r = uds_.readMemoryByAddress(kBase + offset, static_cast<uint8_t>(length));
    lastNrc_ = r.ok ? 0 : r.nrc;
    return r;
}

bool Ic204Backup::verifySignature() {
    auto r = readMem(kSigOffset, 16);
    if (!r.ok || r.data.size() < 16) {
        Log::instance().warn("Signature read at 0x01C0 failed.");
        return false;
    }
    bool ok = (r.data[0] == 0x09);
    for (size_t i = 1; i < 16 && ok; ++i) if (r.data[i] != 0xFF) ok = false;
    Log::instance().info("  0x01C0 -> " + hexu::toHex(r.data) +
                         (ok ? "   signature OK (09 + 15xFF)" : "   signature mismatch"));
    return ok;
}

std::vector<uint8_t> Ic204Backup::readBytes(uint32_t offset, uint8_t length) {
    auto r = readMem(offset, length);
    if (!r.ok) return {};
    return r.data;
}

int Ic204Backup::probeBlockSize() {
    for (int sz : {240, 128, 64, 32, 16}) {
        auto r = readMem(0, sz);
        if (r.ok && r.data.size() >= static_cast<size_t>(sz)) {
            Log::instance().info("  block size " + std::to_string(sz) + " bytes OK.");
            return sz;
        }
        Log::instance().info("  block size " + std::to_string(sz) + " not served.");
    }
    return 0;
}

std::vector<uint8_t> Ic204Backup::readBlockWithFallback(uint32_t offset, int want) {
    std::vector<uint8_t> out;
    out.reserve(want);
    int got = 0;
    while (got < want) {
        int remain = want - got;
        bool advanced = false;
        for (int sz : {remain, 16, 8, 4, 2, 1}) {
            if (sz < 1 || sz > remain) continue;
            auto r = readMem(offset + got, sz);
            if (r.ok && r.data.size() >= static_cast<size_t>(sz)) {
                out.insert(out.end(), r.data.begin(), r.data.begin() + sz);
                got += sz;
                advanced = true;
                break;
            }
        }
        if (!advanced) {
            char b[64];
            std::snprintf(b, sizeof(b), "Block read failed @0x%04X (with fallback).",
                          offset + got);
            Log::instance().error(b);
            return {};
        }
    }
    return out;
}

std::vector<uint8_t> Ic204Backup::fullRead(std::function<void(int,int)> progress,
                                           const std::atomic<bool>& cancel) {
    if (!verifySignature()) {
        Log::instance().error("Base/signature not verified — full read aborted.");
        return {};
    }
    int block = probeBlockSize();
    if (block == 0) {
        Log::instance().error("No block size could be read — full read aborted.");
        return {};
    }
    Log::instance().info("Full read: 16384 bytes, block=" + std::to_string(block));

    // Two passes: read, then read again and compare. ReadMemoryByAddress replies
    // do not echo the address, so a late reply landing on the wrong request would
    // otherwise go into the backup unnoticed.
    std::vector<uint8_t> buf;
    buf.reserve(kEepromSize);
    int sinceAlive = 0;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) Log::instance().info("Verifying: second read pass…");
        int lastPct = -1;
        for (int off = 0; off < kEepromSize; ) {
            if (cancel.load()) { Log::instance().warn("Full read cancelled by operator."); return {}; }
            int want = std::min(block, kEepromSize - off);
            auto chunk = readBlockWithFallback(static_cast<uint32_t>(off), want);
            if (chunk.empty()) return {};
            if (pass == 0) {
                buf.insert(buf.end(), chunk.begin(), chunk.end());
            } else if (!std::equal(chunk.begin(), chunk.end(), buf.begin() + off)) {
                char b[80];
                std::snprintf(b, sizeof(b), "Verify mismatch @0x%04X — backup discarded.", off);
                Log::instance().error(b);
                return {};
            }
            off += want;

            int pct = (off * 100) / kEepromSize;
            if (pct != lastPct) {
                if (progress) progress(pass * kEepromSize + off, 2 * kEepromSize);
                if (pct % 25 == 0) {
                    char b[48]; std::snprintf(b, sizeof(b), "  ... %d%% (0x%04X)", pct, off);
                    Log::instance().info(b);
                }
                lastPct = pct;
            }
            if (++sinceAlive >= 20) { uds_.testerPresent(); sinceAlive = 0; }
        }
    }
    Log::instance().good("Full read complete and verified: 16384 bytes.");
    return buf;
}

std::string Ic204Backup::saveDump(const std::vector<uint8_t>& data,
                                  const std::string& dir,
                                  const std::string& swTag) {
    if (data.empty()) return {};
    std::time_t tt = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    char name[128];
    std::snprintf(name, sizeof(name), "%s/ic204_%s_%04d%02d%02d_%02d%02d%02d.bin",
                  dir.c_str(), swTag.empty() ? "dump" : swTag.c_str(),
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    std::ofstream f(name, std::ios::binary);
    if (!f) { Log::instance().error(std::string("Could not write backup: ") + name); return {}; }
    f.write(reinterpret_cast<const char*>(data.data()), data.size());
    f.close();
    if (!f) { Log::instance().error(std::string("Write failed (disk full?): ") + name); return {}; }
    Log::instance().good(std::string("Backup saved: ") + name);
    return name;
}

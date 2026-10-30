#include "flow/Ic204Backup.h"
#include "util/Log.h"
#include "util/Hex.h"
#include "util/SafeFile.h"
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
        auto r = readMem(kSigOffset, sz);
        if (r.ok && r.data.size() >= static_cast<size_t>(sz)) {
            Log::instance().info("  block size " + std::to_string(sz) + " bytes OK.");
            return sz;
        }
        Log::instance().info("  block size " + std::to_string(sz) + " not served.");
    }
    return 0;
}

bool Ic204Backup::Dump::covers(int offset, int length) const {
    if (data.empty() || offset < 0 || offset + length > kEepromSize) return false;
    for (int c = offset / kChunk; c <= (offset + length - 1) / kChunk; ++c)
        if (!readable[c]) return false;
    return true;
}

bool Ic204Backup::Dump::complete() const {
    return !data.empty() && std::all_of(readable.begin(), readable.end(), [](bool b) { return b; });
}

int Ic204Backup::Dump::protectedBytes() const {
    return static_cast<int>(std::count(readable.begin(), readable.end(), false)) * kChunk;
}

std::vector<std::pair<int, int>> Ic204Backup::Dump::protectedRanges() const {
    std::vector<std::pair<int, int>> out;
    for (size_t i = 0; i < readable.size(); ++i) {
        if (readable[i]) continue;
        int a = static_cast<int>(i) * kChunk;
        if (!out.empty() && out.back().second == a) out.back().second += kChunk;
        else out.push_back({a, a + kChunk});
    }
    return out;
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

bool Ic204Backup::readRange(uint32_t off, int want, Dump& d, bool verify) {
    // Pass 0 stores and marks chunks readable; the verify pass compares.
    auto put = [&](uint32_t at, const std::vector<uint8_t>& src, int n) {
        if (!verify) {
            std::copy(src.begin(), src.begin() + n, d.data.begin() + at);
            for (int c = 0; c < n; c += kChunk) d.readable[(at + c) / kChunk] = true;
            return true;
        }
        if (std::equal(src.begin(), src.begin() + n, d.data.begin() + at)) return true;
        char b[80];
        std::snprintf(b, sizeof(b), "Verify mismatch @0x%04X - backup discarded.", at);
        Log::instance().error(b);
        return false;
    };
    // Read one chunk-sized piece; a protected piece is recorded, not an error.
    auto piece = [&](uint32_t at, int n) {
        auto r = readMem(at, n);
        if (r.ok && r.data.size() >= static_cast<size_t>(n)) return put(at, r.data, n);
        if (lastNrc_ == 0x33) {
            if (!verify) return true;                    // stays marked protected
            char b[96];
            std::snprintf(b, sizeof(b), "0x%04X was readable, now refused - backup discarded.", at);
            Log::instance().error(b);
            return false;
        }
        auto bytes = readBlockWithFallback(at, n);       // timeouts etc.: smaller reads
        return !bytes.empty() && put(at, bytes, n);
    };

    bool anyProtected = false;
    for (int c = 0; c < want; c += kChunk)
        if (!d.readable[(off + c) / kChunk]) anyProtected = true;

    if (!verify || !anyProtected) {
        auto r = readMem(off, want);
        if (r.ok && r.data.size() >= static_cast<size_t>(want)) return put(off, r.data, want);
        if (lastNrc_ != 0x33) {
            auto bytes = readBlockWithFallback(off, want);
            return !bytes.empty() && put(off, bytes, want);
        }
    }
    // Part of this block is protected: go chunk by chunk to map it exactly.
    // On the verify pass, protected chunks are skipped rather than asked again.
    for (int c = 0; c < want; c += kChunk) {
        uint32_t at = off + c;
        if (verify && !d.readable[at / kChunk]) continue;
        if (!piece(at, std::min(kChunk, want - c))) return false;
    }
    return true;
}

Ic204Backup::Dump Ic204Backup::fullRead(std::function<void(int,int)> progress,
                                        const std::atomic<bool>& cancel) {
    if (!verifySignature()) {
        Log::instance().error("Base/signature not verified - full read aborted.");
        return {};
    }
    int block = probeBlockSize();
    if (block == 0) {
        Log::instance().error("No block size could be read - full read aborted.");
        return {};
    }
    Log::instance().info("Full read: 16384 bytes, block=" + std::to_string(block));

    // Two passes: read, then read again and compare. ReadMemoryByAddress replies
    // do not echo the address, so a late reply landing on the wrong request would
    // otherwise go into the backup unnoticed.
    Dump d;
    d.data.assign(kEepromSize, 0x00);
    d.readable.assign(kEepromSize / kChunk, false);
    int sinceAlive = 0;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) {
            if (d.protectedBytes() == kEepromSize) {
                Log::instance().error("Every range was refused (7F 23 33) - nothing to back up.");
                return {};
            }
            Log::instance().info("Verifying: second read pass...");
        }
        int lastPct = -1;
        for (int off = 0; off < kEepromSize; ) {
            if (cancel.load()) { Log::instance().warn("Full read cancelled by operator."); return {}; }
            int want = std::min(block, kEepromSize - off);
            if (!readRange(static_cast<uint32_t>(off), want, d, pass == 1)) return {};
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
    if (d.complete()) {
        Log::instance().good("Full read complete and verified: 16384 bytes.");
    } else {
        Log::instance().warn("Read and verified " + std::to_string(kEepromSize - d.protectedBytes()) +
                             " of 16384 bytes. These ranges are protected without "
                             "SecurityAccess (7F 23 33) and were NOT read:");
        for (auto [a, b] : d.protectedRanges()) {
            char t[64];
            std::snprintf(t, sizeof(t), "    0x%04X-0x%04X (%d bytes)", a, b - 1, b - a);
            Log::instance().warn(t);
        }
    }
    return d;
}

std::string Ic204Backup::saveDump(const Dump& dump,
                                  const std::string& dir,
                                  const std::string& swTag) {
    const auto& data = dump.data;
    if (data.empty()) return {};
    bool partial = !dump.complete();
    std::time_t tt = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d_%02d%02d%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    // std::string, not a fixed buffer: a long backup folder must not truncate the name.
    std::string base = dir + "/ic204_" + (swTag.empty() ? std::string("dump") : swTag) + "_" +
                       stamp + (partial ? "_PARTIAL" : "");
    std::string name = safefile::freshPath(base, ".bin");
    if (!safefile::writeNew(name, data.data(), data.size())) return {};
    if (partial) {
        // Sidecar map, so nobody mistakes the 00-filled gaps for real data.
        std::string mapName = name.substr(0, name.size() - 4) + ".txt";
        std::ofstream m(mapName);
        m << "IC204 EEPROM PARTIAL backup - NOT a complete image.\n\n"
          << "The cluster refused these ranges without SecurityAccess (7F 23 33).\n"
          << "They were NOT read and are filled with 00 in the .bin:\n";
        for (auto [a, b] : dump.protectedRanges()) {
            char t[64];
            std::snprintf(t, sizeof(t), "  0x%04X-0x%04X (%d bytes)\n", a, b - 1, b - a);
            m << t;
        }
        m << "\nEvery other byte was read twice and matched.\n"
          << "Never write this .bin back to a cluster as a whole: the 00-filled\n"
          << "ranges would overwrite real data.\n";
        m.close();
        if (!m) { Log::instance().error("Could not write the protected-range map: " + mapName); return {}; }
        Log::instance().warn("PARTIAL backup saved: " + name);
        Log::instance().info("  protected ranges listed in " + mapName);
        return name;
    }
    Log::instance().good("Backup saved: " + name);
    return name;
}

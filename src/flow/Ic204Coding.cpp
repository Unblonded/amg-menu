#include "flow/Ic204Coding.h"
#include "flow/ClusterVariants.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <fstream>
#include <ctime>
#include <cstdio>

static std::string hex9(const std::array<uint8_t, 9>& b) {
    return hexu::toHex(std::vector<uint8_t>(b.begin(), b.end()));
}

std::array<uint8_t, 9> Ic204Coding::readCoding(bool& ok) {
    std::array<uint8_t, 9> out{};
    auto d = io_.readBytes(Ic204Backup::kCodingOff, 9);
    ok = d.size() >= 9;
    if (ok) for (int i = 0; i < 9; ++i) out[i] = d[i];
    return out;
}

std::string Ic204Coding::saveOldBytes(const std::array<uint8_t, 9>& bytes,
                                      const std::string& dir, const std::string& swTag,
                                      const char* kind) {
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
    std::string base = dir + "/ic204_0x1D0_" + std::string(kind ? kind : "before") + "_" +
                       (swTag.empty() ? std::string("dump") : swTag) + "_" + stamp;
    std::ofstream bin(base + ".bin", std::ios::binary);
    if (!bin) { Log::instance().error("Could not save 0x1D0 bytes: " + base + ".bin"); return {}; }
    bin.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    bin.close();
    if (!bin) { Log::instance().error("Write failed saving 0x1D0 bytes: " + base + ".bin"); return {}; }
    std::ofstream txt(base + ".txt");
    if (txt) {
        txt << "IC204 AMG coding window (0x01D0), 9 bytes.\n"
            << "hex: " << hex9(bytes) << "\n"
            << "Write these exact bytes back to 0x1D0 to restore this state.\n";
        txt.close();
    }
    return base + ".bin";
}

Ic204Coding::Result Ic204Coding::writeCoding(const std::array<uint8_t, 9>& target,
                                             const std::string& dir, const std::string& swTag) {
    Result r;

    if (!io_.verifySignature()) {
        r.status = Result::Status::AbortedSignature;
        r.message = "Signature at 0x1C0 did not verify - refusing to write.";
        Log::instance().error(r.message);
        return r;
    }

    bool ok = false;
    r.before = readCoding(ok);
    if (!ok) {
        r.status = Result::Status::AbortedReadCurrent;
        r.message = "Could not read the current 0x1D0 bytes - refusing to write.";
        Log::instance().error(r.message);
        return r;
    }
    Log::instance().info("  current 0x1D0: " + hex9(r.before));

    // Never overwrite bytes we don't understand.
    bool recognized = variants::isAllFF(r.before) || !variants::matchAll(r.before).empty();
    if (!recognized) {
        r.status = Result::Status::AbortedUnrecognized;
        r.message = "0x1D0 holds data matching no known preset - refusing to write for safety.";
        Log::instance().error(r.message);
        return r;
    }

    if (r.before == target) {
        r.after = r.before;
        r.status = Result::Status::NothingToDo;
        r.message = "0x1D0 already equals the target - nothing written.";
        Log::instance().good(r.message);
        return r;
    }

    // Save the old bytes BEFORE touching anything.
    r.oldBytesPath = saveOldBytes(r.before, dir, swTag);
    if (r.oldBytesPath.empty()) {
        r.status = Result::Status::AbortedOldBackupFailed;
        r.message = "Could not save the pre-write bytes - refusing to write.";
        Log::instance().error(r.message);
        return r;
    }
    Log::instance().good("  pre-write bytes saved: " + r.oldBytesPath);

    std::vector<uint8_t> tgt(target.begin(), target.end());
    Log::instance().info("  writing 0x1D0 <- " + hex9(target));
    auto w = uds_.writeMemoryByAddress(ITransport::kCodingWriteAddr, tgt);
    if (!w.ok) {
        r.status = Result::Status::WriteFailed;
        r.message = "Write rejected (" + (w.note.empty() ? std::string("no 7D") : w.note) +
                    ") - cluster unchanged.";
        Log::instance().error(r.message);
        return r;
    }

    r.after = readCoding(ok);
    if (ok && r.after == target) {
        r.status = Result::Status::Ok;
        r.message = "Write verified: 0x1D0 now " + hex9(r.after) + ".";
        Log::instance().good(r.message);
        return r;
    }

    // Read-back wrong: put the old bytes back.
    Log::instance().error("  read-back mismatch (got " + (ok ? hex9(r.after) : std::string("no read")) +
                          ") - restoring the old bytes.");
    auto rb = uds_.writeMemoryByAddress(ITransport::kCodingWriteAddr,
                                        std::vector<uint8_t>(r.before.begin(), r.before.end()));
    bool ok2 = false;
    auto check = readCoding(ok2);
    if (rb.ok && ok2 && check == r.before) {
        r.after = check;
        r.status = Result::Status::VerifyFailedRestored;
        r.message = "Write did not verify; the original bytes were restored and confirmed.";
        Log::instance().warn(r.message);
        return r;
    }
    r.after = ok2 ? check : std::array<uint8_t, 9>{};
    r.status = Result::Status::VerifyFailedNotRestored;
    r.message = "WRITE DID NOT VERIFY AND RESTORE FAILED. Do not power-cycle. Old bytes are in " +
                r.oldBytesPath + ".";
    Log::instance().error(r.message);
    return r;
}

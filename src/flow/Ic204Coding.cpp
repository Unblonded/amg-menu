#include "flow/Ic204Coding.h"
#include "flow/ClusterVariants.h"
#include "flow/OriginalBytes.h"
#include "util/Log.h"
#include "util/Hex.h"
#include "util/SafeFile.h"
#include <chrono>
#include <ctime>
#include <cstdio>
#include <fstream>
#include <thread>

static std::string hex9(const std::array<uint8_t, 9>& b) {
    return hexu::toHex(std::vector<uint8_t>(b.begin(), b.end()));
}

static void sleepMs(int ms) {
    if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

static std::string stampNow() {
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
    return stamp;
}

// Written straight to disk, so a crash or power loss mid-write still leaves a
// record of what was on the cluster and what was being written to it.
static bool journal(const std::string& dir, const std::string& text) {
    return safefile::appendLine(dir + "/ic204_write_journal.log", stampNow() + "  " + text);
}

std::optional<std::array<uint8_t, 9>> Ic204Coding::readStable(int attempts, int delayMs) {
    std::optional<std::array<uint8_t, 9>> last;
    for (int i = 0; i < attempts; ++i) {
        if (i) sleepMs(delayMs);
        auto d = io_.readBytes(Ic204Backup::kCodingOff, 9);
        if (d.size() != 9) { last.reset(); continue; }
        std::array<uint8_t, 9> cur{};
        std::copy(d.begin(), d.end(), cur.begin());
        if (last && *last == cur) return cur;
        last = cur;
    }
    return std::nullopt;
}

std::optional<std::vector<uint8_t>> Ic204Coding::readNeighbours(int attempts, int delayMs) {
    for (int i = 0; i < attempts; ++i) {
        if (i) sleepMs(delayMs);
        auto sig  = io_.readBytes(Ic204Backup::kSigOffset, 16);
        auto tail = io_.readBytes(Ic204Backup::kCodingOff + 9, 7);
        if (sig.size() != 16 || tail.size() != 7) continue;
        sig.insert(sig.end(), tail.begin(), tail.end());
        return sig;
    }
    return std::nullopt;
}

std::string Ic204Coding::saveOldBytes(const std::array<uint8_t, 9>& bytes,
                                      const std::string& dir, const std::string& swTag,
                                      const char* kind) {
    std::string base = dir + "/ic204_0x1D0_" + std::string(kind ? kind : "before") + "_" +
                       (swTag.empty() ? std::string("dump") : swTag) + "_" + stampNow();
    std::string bin = safefile::freshPath(base, ".bin");
    if (!safefile::writeNew(bin, bytes.data(), bytes.size())) return {};
    std::string txt = "IC204 AMG coding window (0x01D0), 9 bytes.\n"
                      "sw:  " + (swTag.empty() ? std::string("(not identified)") : swTag) + "\n"
                      "hex: " + hex9(bytes) + "\n"
                      "Write these exact bytes back to 0x1D0 to restore this state.\n";
    safefile::writeNew(bin.substr(0, bin.size() - 4) + ".txt",
                       reinterpret_cast<const uint8_t*>(txt.data()), txt.size());
    return bin;
}

Ic204Coding::Result Ic204Coding::finish(Result r, Result::Status status,
                                        const std::string& message, const Request& req) {
    using S = Result::Status;
    r.status  = status;
    r.message = message;
    if (r.ok()) Log::instance().good(message);
    else if (status == S::VerifyFailedRestored) Log::instance().warn(message);
    else Log::instance().error(message);
    if (!r.oldBytesPath.empty())
        journal(req.dir, "result: " + message + " (read-back " + hex9(r.after) + ")");
    return r;
}

Ic204Coding::Result Ic204Coding::restartCluster(Result r, const std::string& verified,
                                                const Request& req) {
    using S = Result::Status;
    const std::string manual = " Turn the ignition off, lock the car and let it sleep to apply it.";
    std::string stop = req.interlock ? req.interlock() : std::string();
    if (!stop.empty())
        return finish(r, S::Ok, verified + " Restart skipped: " + stop + manual, req);

    journal(req.dir, "restart: sending 11 01");
    Log::instance().info("  restarting the cluster (11 01)...");
    auto reset = uds_.ecuHardReset();
    if (!reset.ok && reset.nrc)
        return finish(r, S::Ok, verified + " The cluster refused the restart (" + reset.note + ")." +
                                manual, req);
    r.resetSent = true;

    sleepMs(req.restartWaitMs);
    auto back = readStable(kPostResetReads, req.settleMs);
    if (!back)
        return finish(r, S::Ok, verified + " Restart sent, but the cluster hasn't answered yet: "
                                "probe again to confirm.", req);
    r.after = *back;
    if (r.after != req.target)
        return finish(r, S::LostAfterRestart,
                      "0x1D0 CHANGED ACROSS THE RESTART: it now reads " + hex9(r.after) +
                      ". Old bytes are in " + r.oldBytesPath + ".", req);
    return finish(r, S::Ok, verified + " Cluster restarted and still reads the new bytes.", req);
}

Ic204Coding::Result Ic204Coding::writeCoding(const Request& req) {
    using S = Result::Status;
    Result r;

    if (!variants::isRecognized(req.target) && !req.restoreExact)
        return finish(r, S::AbortedBadTarget,
                      "Target " + hex9(req.target) + " is not cleared or a known preset - "
                      "refusing to write.", req);

    if (!io_.verifySignature())
        return finish(r, S::AbortedSignature,
                      "Signature at 0x1C0 did not verify - refusing to write.", req);

    auto current = readStable(kPreWriteReads, 0);
    if (!current)
        return finish(r, S::AbortedReadCurrent,
                      "Could not read the current 0x1D0 bytes reliably - refusing to write.", req);
    r.before = *current;
    Log::instance().info("  current 0x1D0: " + hex9(r.before));

    // The operator confirmed a specific change; a different one is not approved.
    if (r.before != req.expectedCurrent)
        return finish(r, S::AbortedChanged,
                      "0x1D0 is now " + hex9(r.before) + ", not the " + hex9(req.expectedCurrent) +
                      " you confirmed - refusing to write. Probe again.", req);

    // Never overwrite bytes we don't understand.
    if (!variants::isRecognized(r.before) && !req.allowUnrecognizedCurrent)
        return finish(r, S::AbortedUnrecognized,
                      "0x1D0 holds data matching no known preset - refusing to write for safety.",
                      req);

    if (r.before == req.target) {
        r.after = r.before;
        return finish(r, S::NothingToDo, "0x1D0 already equals the target - nothing written.", req);
    }

    auto nearBefore = readNeighbours(kPreWriteReads, req.settleMs);
    if (!nearBefore)
        return finish(r, S::AbortedReadCurrent,
                      "Could not read the bytes around 0x1D0 - refusing to write.", req);

    // The way back comes first: no original on disk, no write.
    const std::string& originalDir = req.originalDir.empty() ? req.dir : req.originalDir;
    if (req.swTag.empty() || !original::ensure(originalDir, req.swTag, r.before)) {
        if (!req.allowUnrecognizedCurrent)
            return finish(r, S::AbortedOldBackupFailed,
                          "Could not save this cluster's original bytes - refusing to write.", req);
        Log::instance().warn("  Could not check the original bytes file; carrying on with the restore.");
    }

    // Save the old bytes BEFORE touching anything.
    r.oldBytesPath = saveOldBytes(r.before, req.dir, req.swTag);
    if (r.oldBytesPath.empty())
        return finish(r, S::AbortedOldBackupFailed,
                      "Could not save the pre-write bytes - refusing to write.", req);
    Log::instance().good("  pre-write bytes saved: " + r.oldBytesPath);
    if (!journal(req.dir, std::string(req.dryRun ? "rehearsal" : "write") + ": sw " + req.swTag + "  " + hex9(r.before) + " -> " +
                          hex9(req.target) + "  old bytes in " + r.oldBytesPath))
        return finish(r, S::AbortedOldBackupFailed,
                      "Could not record the write in the journal - refusing to write.", req);

    if (req.interlock) {
        std::string stop = req.interlock();
        if (!stop.empty())
            return finish(r, S::AbortedInterlock, "Write stopped before sending: " + stop, req);
    }

    if (req.dryRun) {
        r.after = r.before;
        return finish(r, S::Rehearsed, "Rehearsal passed: every check before the write succeeded, "
                                       "and nothing was written.", req);
    }

    std::vector<uint8_t> tgt(req.target.begin(), req.target.end());
    Log::instance().info("  writing 0x1D0 <- " + hex9(req.target));
    if (req.restoreExact) uds_.allowExactValueOnce(req.target);
    auto w = uds_.writeMemoryByAddress(ITransport::kCodingWriteAddr, tgt);
    std::string why = w.note.empty() ? std::string("no 7D") : w.note;

    // Whatever the reply said, only the bytes themselves show what happened.
    sleepMs(req.settleMs);
    auto after = readStable(kPostWriteReads, req.settleMs);
    // Unchanged isn't final unless the cluster said no: it may have accepted the
    // write and still be serving the old bytes while the EEPROM is busy.
    bool refused = !w.ok && w.nrc != 0;
    for (int i = 0; !refused && after && *after == r.before && i < kPostWriteReads; ++i) {
        sleepMs(req.settleMs);
        after = readStable(kPreWriteReads, req.settleMs);
    }
    if (!after)
        return finish(r, S::VerifyUnknown,
                      "WRITE STATE UNKNOWN: the write was sent (" + (w.ok ? std::string("7D") : why) +
                      ") but 0x1D0 can't be read back. Keep the ignition on and the charger "
                      "connected, reconnect, and probe. Old bytes are in " + r.oldBytesPath + ".",
                      req);
    r.after = *after;

    if (r.after == req.target) {
        auto nearAfter = readNeighbours(kPostWriteReads, req.settleMs);
        if (!nearAfter || *nearAfter != *nearBefore)
            return finish(r, S::NeighboursChanged,
                          "0x1D0 verified, but the bytes around it " +
                          std::string(nearAfter ? "changed" : "could not be re-read") +
                          ". Compare against your full backup before driving.", req);
        return restartCluster(r, "Write verified: 0x1D0 now " + hex9(r.after) + ".", req);
    }

    if (r.after == r.before)
        return finish(r, S::WriteFailed,
                      (w.ok ? std::string("The cluster acknowledged the write but 0x1D0 did not change")
                            : "Write refused (" + why + ")") +
                      " - read back and confirmed the cluster is unchanged.", req);

    // Neither old nor new: put the old bytes back.
    Log::instance().error("  read-back mismatch (got " + hex9(r.after) +
                          ") - restoring the old bytes.");
    std::vector<uint8_t> old(r.before.begin(), r.before.end());
    for (int i = 0; i < kRestoreTries; ++i) {
        uds_.allowExactValueOnce(r.before);   // the cluster's own bytes, whatever they are
        uds_.writeMemoryByAddress(ITransport::kCodingWriteAddr, old);
        sleepMs(req.settleMs);
        auto check = readStable(kPostWriteReads, req.settleMs);
        if (!check)                       // never a second write on a guess
            return finish(r, S::VerifyUnknown,
                          "WRITE STATE UNKNOWN: the restore was sent but 0x1D0 can't be read "
                          "back. Keep the ignition on and the charger connected, reconnect, and "
                          "probe. Old bytes are in " + r.oldBytesPath + ".", req);
        r.after = *check;
        if (r.after == r.before)
            return finish(r, S::VerifyFailedRestored,
                          "Write did not verify; the original bytes were restored and confirmed.",
                          req);
    }
    return finish(r, S::VerifyFailedNotRestored,
                  "WRITE DID NOT VERIFY AND RESTORE FAILED. Do not power-cycle. Old bytes are in " +
                  r.oldBytesPath + ".", req);
}

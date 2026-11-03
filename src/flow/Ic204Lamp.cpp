#include "flow/Ic204Lamp.h"
#include "util/Log.h"
#include "util/Hex.h"
#include "util/SafeFile.h"
#include <chrono>
#include <ctime>
#include <cstdio>
#include <thread>

static std::string hex10(const std::array<uint8_t, 10>& b) {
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

static bool journal(const std::string& dir, const std::string& text) {
    return safefile::appendLine(dir + "/ic204_write_journal.log", stampNow() + "  " + text);
}

std::optional<std::array<uint8_t, 10>> Ic204Lamp::readStable(int attempts, int delayMs) {
    std::optional<std::array<uint8_t, 10>> last;
    for (int i = 0; i < attempts; ++i) {
        if (i) sleepMs(delayMs);
        auto d = io_.readBytes(Ic204Backup::kPreheatOff, Ic204Backup::kLampLen);
        if ((int)d.size() != Ic204Backup::kLampLen) { last.reset(); continue; }
        std::array<uint8_t, 10> cur{};
        std::copy(d.begin(), d.end(), cur.begin());
        if (last && *last == cur) return cur;
        last = cur;
    }
    return std::nullopt;
}

std::string Ic204Lamp::saveOldBytes(const std::array<uint8_t, 10>& bytes,
                                    const std::string& dir, const std::string& swTag,
                                    const char* kind) {
    std::string base = dir + "/ic204_0x0260_" + std::string(kind ? kind : "before") + "_" +
                       (swTag.empty() ? std::string("dump") : swTag) + "_" + stampNow();
    std::string bin = safefile::freshPath(base, ".bin");
    if (!safefile::writeNew(bin, bytes.data(), bytes.size())) return {};
    std::string txt = "IC204 lamp window (0x0260), 10 bytes. Byte 9 (0x0269) is the selector.\n"
                      "sw:  " + (swTag.empty() ? std::string("(not identified)") : swTag) + "\n"
                      "hex: " + hex10(bytes) + "\n"
                      "Write these exact bytes back to 0x0260 to restore this state.\n";
    safefile::writeNew(bin.substr(0, bin.size() - 4) + ".txt",
                       reinterpret_cast<const uint8_t*>(txt.data()), txt.size());
    return bin;
}

Ic204Lamp::Result Ic204Lamp::finish(Result r, Result::Status status,
                                    const std::string& message, const Request& req) {
    using St = Result::Status;
    r.status  = status;
    r.message = message;
    if (r.ok()) Log::instance().good(message);
    else if (status == St::VerifyFailedRestored) Log::instance().warn(message);
    else Log::instance().error(message);
    if (!r.oldBytesPath.empty())
        journal(req.dir, "lamp result: " + message + " (read-back " + hex10(r.after) + ")");
    return r;
}

Ic204Lamp::Result Ic204Lamp::restartCluster(Result r, const std::string& verified,
                                            const Request& req) {
    using St = Result::Status;
    const std::string manual = " Turn the ignition off, lock the car and let it sleep to apply it.";
    std::string stop = req.interlock ? req.interlock() : std::string();
    if (!stop.empty())
        return finish(r, St::Ok, verified + " Restart skipped: " + stop + manual, req);

    journal(req.dir, "lamp restart: sending 11 01");
    Log::instance().info("  restarting the cluster (11 01)...");
    auto reset = uds_.ecuHardReset();
    if (!reset.ok && reset.nrc)
        return finish(r, St::Ok, verified + " The cluster refused the restart (" + reset.note + ")." +
                                manual, req);
    r.resetSent = true;

    sleepMs(req.restartWaitMs);
    auto back = readStable(kPostResetReads, req.settleMs);
    if (!back)
        return finish(r, St::Ok, verified + " Restart sent, but the cluster hasn't answered yet: "
                                "read 0x0260 again to confirm.", req);
    r.after = *back;
    if (r.after[9] != req.selector)
        return finish(r, St::LostAfterRestart,
                      "0x0269 CHANGED ACROSS THE RESTART: it now reads " + hex10(r.after) +
                      ". Old bytes are in " + r.oldBytesPath + ".", req);
    return finish(r, St::Ok, verified + " Cluster restarted and still reads the new selector.", req);
}

Ic204Lamp::Result Ic204Lamp::writeLamp(const Request& req) {
    using St = Result::Status;
    Result r;

    if (!ITransport::isAllowedLampSelector(req.selector)) {
        char b[80];
        std::snprintf(b, sizeof(b), "Lamp selector 0x%02X is not a vetted value - refusing to write.",
                      req.selector);
        return finish(r, St::AbortedBadSelector, b, req);
    }

    if (!io_.verifySignature())
        return finish(r, St::AbortedSignature,
                      "Signature at 0x1C0 did not verify - refusing to write.", req);

    auto current = readStable(kPreWriteReads, 0);
    if (!current)
        return finish(r, St::AbortedReadCurrent,
                      "Could not read the current 0x0260 bytes reliably - refusing to write.", req);
    r.before = *current;
    Log::instance().info("  current 0x0260: " + hex10(r.before));

    // The operator confirmed a specific starting point; a different one is not approved.
    if (r.before != req.expectedCurrent)
        return finish(r, St::AbortedChanged,
                      "0x0260 is now " + hex10(r.before) + ", not the " + hex10(req.expectedCurrent) +
                      " you confirmed - refusing to write. Probe the lamp again.", req);

    // Build the target FROM the read-back bytes: only 0x0269 (byte 9) changes.
    std::array<uint8_t, 10> target = r.before;
    target[9] = req.selector;

    if (r.before == target) {
        r.after = r.before;
        return finish(r, St::NothingToDo, "0x0269 already holds that selector - nothing written.", req);
    }

    // Save the old bytes BEFORE touching anything.
    r.oldBytesPath = saveOldBytes(r.before, req.dir, req.swTag);
    if (r.oldBytesPath.empty())
        return finish(r, St::AbortedOldBackupFailed,
                      "Could not save the pre-write 0x0260 bytes - refusing to write.", req);
    Log::instance().good("  pre-write lamp bytes saved: " + r.oldBytesPath);
    if (!journal(req.dir, std::string(req.dryRun ? "lamp rehearsal" : "lamp write") + ": sw " +
                          req.swTag + "  " + hex10(r.before) + " -> " + hex10(target) +
                          "  old bytes in " + r.oldBytesPath))
        return finish(r, St::AbortedOldBackupFailed,
                      "Could not record the lamp write in the journal - refusing to write.", req);

    if (req.interlock) {
        std::string stop = req.interlock();
        if (!stop.empty())
            return finish(r, St::AbortedInterlock, "Lamp write stopped before sending: " + stop, req);
    }

    if (req.dryRun) {
        r.after = r.before;
        return finish(r, St::Rehearsed, "Lamp rehearsal passed: every check before the write "
                                        "succeeded, and nothing was written.", req);
    }

    std::vector<uint8_t> tgt(target.begin(), target.end());
    Log::instance().info("  writing 0x0260 <- " + hex10(target));
    uds_.allowLampValueOnce(target);
    auto w = uds_.writeMemoryByAddress(ITransport::kLampWriteAddr, tgt);
    std::string why = w.note.empty() ? std::string("no 7D") : w.note;

    sleepMs(req.settleMs);
    auto after = readStable(kPostWriteReads, req.settleMs);
    bool refused = !w.ok && w.nrc != 0;
    for (int i = 0; !refused && after && *after == r.before && i < kPostWriteReads; ++i) {
        sleepMs(req.settleMs);
        after = readStable(kPreWriteReads, req.settleMs);
    }
    if (!after)
        return finish(r, St::VerifyUnknown,
                      "LAMP WRITE STATE UNKNOWN: the write was sent (" +
                      (w.ok ? std::string("7D") : why) + ") but 0x0260 can't be read back. Keep "
                      "the ignition on and the charger connected, reconnect, and read it. Old bytes "
                      "are in " + r.oldBytesPath + ".", req);
    r.after = *after;

    if (r.after == target)
        return restartCluster(r, "Lamp write verified: 0x0260 now " + hex10(r.after) + ".", req);

    if (r.after == r.before)
        return finish(r, St::WriteFailed,
                      (w.ok ? std::string("The cluster acknowledged the lamp write but 0x0260 did "
                                          "not change")
                            : "Lamp write refused (" + why + ")") +
                      " - read back and confirmed the cluster is unchanged.", req);

    // Neither old nor new: put the exact old bytes back.
    Log::instance().error("  lamp read-back mismatch (got " + hex10(r.after) +
                          ") - restoring the old bytes.");
    std::vector<uint8_t> old(r.before.begin(), r.before.end());
    for (int i = 0; i < kRestoreTries; ++i) {
        uds_.allowLampValueOnce(r.before);     // the cluster's own bytes, whatever they are
        uds_.writeMemoryByAddress(ITransport::kLampWriteAddr, old);
        sleepMs(req.settleMs);
        auto check = readStable(kPostWriteReads, req.settleMs);
        if (!check)
            return finish(r, St::VerifyUnknown,
                          "LAMP WRITE STATE UNKNOWN: the restore was sent but 0x0260 can't be read "
                          "back. Keep the ignition on and the charger connected, reconnect, and read "
                          "it. Old bytes are in " + r.oldBytesPath + ".", req);
        r.after = *check;
        if (r.after == r.before)
            return finish(r, St::VerifyFailedRestored,
                          "Lamp write did not verify; the original bytes were restored and confirmed.",
                          req);
    }
    return finish(r, St::VerifyFailedNotRestored,
                  "LAMP WRITE DID NOT VERIFY AND RESTORE FAILED. Do not power-cycle. Old bytes are "
                  "in " + r.oldBytesPath + ".", req);
}

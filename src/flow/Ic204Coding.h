#pragma once
#include "uds/UdsClient.h"
#include "flow/Ic204Backup.h"
#include "transport/ITransport.h"
#include <array>
#include <functional>
#include <optional>
#include <string>
#include <cstdint>

// Writes the 9-byte AMG coding window at 0x1D0, and ONLY that window. This is
// the single place in the app that changes the cluster, and it is deliberately
// cautious, matching how the Android app does it and going further:
//
//   1. refuse a target that is neither cleared (all FF) nor a known preset,
//      unless it is the cluster's own saved bytes being restored,
//   2. verify the 0x1C0 signature (confirm we're on IC204),
//   3. read the current 9 bytes twice, and refuse unless both reads agree with
//      what the operator was shown when they confirmed,
//   4. refuse if they are neither cleared nor a known preset (never overwrite
//      data we don't understand), except an explicit restore,
//   5. snapshot the neighbouring bytes,
//   6. make sure this cluster's original bytes are on disk, or refuse (a restore
//      only warns: a damaged file must not block recovery), then save the current
//      bytes to a file, and journal the intent, BEFORE writing,
//   7. run the caller's last-moment interlock (voltage, cancel),
//   8. write the target, once,
//   9. read back whatever the write's reply said: no answer or a rejection does
//      not prove the cluster is unchanged,
//  10. if the bytes are wrong, write the old bytes back and verify the restore.
//      If they can't be read at all, write nothing more: a blind write can only
//      add to what is already unknown.
//  11. check the neighbouring bytes were left alone, and journal the outcome,
//  12. only if all of that verified, restart the cluster (11 01) so it takes up
//      the new bytes, then read them again to prove they survived the restart.
//
// A rehearsal (Request::dryRun) runs steps 1-7 for real and stops there, so a
// cluster or setup that would make the write fail shows up with nothing at stake.
//
// SecurityAccess (levels 9 and 13) and the transport's write-enable must already
// be set up by the caller; the transport additionally refuses any 3D write that
// is not exactly this window with a recognized value.
class Ic204Coding {
public:
    static_assert(ITransport::kCodingWriteAddr == Ic204Backup::kBase + Ic204Backup::kCodingOff,
                  "coding write address must match the read offset");
    static_assert(ITransport::kEepromBase == Ic204Backup::kBase &&
                  ITransport::kEepromSize == (uint32_t)Ic204Backup::kEepromSize,
                  "wire gate read window must match the backup window");
    static_assert(ITransport::kCodingWriteLen == 9, "coding window is 9 bytes");

    struct Request {
        std::array<uint8_t, 9> target{};
        std::array<uint8_t, 9> expectedCurrent{};  // the bytes the operator confirmed over
        bool        allowUnrecognizedCurrent = false; // restore only: lets a bad state be fixed
        bool        restoreExact = false;          // restore of this cluster's own saved bytes,
                                                   // which may not be in the preset table
        std::string dir;                           // pre-write file + journal go here
        std::string originalDir;                   // original bytes file; empty = dir
        std::string swTag;                         // tags the file name
        // Called immediately before the write. Non-empty = the reason to stop.
        std::function<std::string()> interlock;
        int         settleMs = 300;                // wait between read-back attempts
        int         restartWaitMs = 3000;          // cluster boot time after 11 01
        bool        dryRun   = false;              // stop before sending anything
    };

    struct Result {
        enum class Status {
            Ok,                       // written and read back equal to target
            NothingToDo,              // already equal to target
            Rehearsed,                // dry run: every check passed, nothing written
            AbortedBadTarget,         // target is not FF and not a known preset
            AbortedSignature,         // 0x1C0 check failed
            AbortedReadCurrent,       // couldn't read the bytes reliably
            AbortedChanged,           // bytes differ from what the operator confirmed
            AbortedUnrecognized,      // current bytes are not FF and not a known preset
            AbortedOldBackupFailed,   // couldn't save the old bytes -> never wrote
            AbortedInterlock,         // the last-moment check said stop -> never wrote
            WriteFailed,              // refused, and verified that nothing changed
            VerifyFailedRestored,     // read-back wrong, old bytes written back OK
            VerifyFailedNotRestored,  // read-back wrong AND restore failed -> keep power on
            VerifyUnknown,            // write sent, bytes can't be read -> state unknown
            NeighboursChanged,        // target verified, but bytes nearby changed
            LostAfterRestart,         // verified, but the restart brought other bytes back
        };
        Status                 status = Status::AbortedSignature;
        std::array<uint8_t, 9> before{};       // bytes read before the write
        std::array<uint8_t, 9> after{};        // read-back after the write
        std::string            oldBytesPath;   // where the pre-write bytes were saved
        bool                   resetSent = false; // 11 01 went out
        std::string            message;
        bool ok() const {
            return status == Status::Ok || status == Status::NothingToDo ||
                   status == Status::Rehearsed;
        }
    };

    Ic204Coding(UdsClient& uds, Ic204Backup& io) : uds_(uds), io_(io) {}

    Result writeCoding(const Request& req);

    // Save 9 bytes to a timestamped file with a short header. Returns the path.
    // `kind` tags the filename/header: "before" for a pre-write snapshot (the
    // default, used by writeCoding) or e.g. "saved" for a standalone backup.
    // Never overwrites an earlier file; the saved bytes are read back.
    static std::string saveOldBytes(const std::array<uint8_t, 9>& bytes,
                                    const std::string& dir, const std::string& swTag,
                                    const char* kind = "before");

    // Two reads in a row that agree, so a late reply can't pass for the answer.
    std::optional<std::array<uint8_t, 9>> readStable(int attempts, int delayMs);

private:
    static constexpr int kPreWriteReads  = 4;
    static constexpr int kPostWriteReads = 12;   // ~3 s at the default settle time
    static constexpr int kPostResetReads = 8;    // each can wait out a timeout while it boots
    static constexpr int kRestoreTries   = 2;    // matches ITransport::kWriteBudget - 1

    // The bytes around the window: 0x1C0-0x1CF and 0x1D9-0x1DF. Retried, because a
    // busy cluster missing one reply must not look like damage.
    std::optional<std::vector<uint8_t>> readNeighbours(int attempts, int delayMs);
    Result finish(Result r, Result::Status status, const std::string& message, const Request& req);
    // The last step of a fully verified write. Failing to restart isn't a failed
    // write, so only bytes that change across the restart make this not Ok.
    Result restartCluster(Result r, const std::string& verified, const Request& req);

    UdsClient&   uds_;
    Ic204Backup& io_;
};

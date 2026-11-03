#pragma once
#include "uds/UdsClient.h"
#include "flow/Ic204Backup.h"
#include "transport/ITransport.h"
#include <array>
#include <functional>
#include <optional>
#include <string>
#include <cstdint>

// Writes the 10-byte "lamp" window at 0x0260, changing ONLY byte 9 (address
// 0x0269) - the lamp-layout selector that decides whether the preheat/CNG glow
// symbol or the ESP/traction telltale drives that position on the AMG cluster
// face. Bytes 0-8 are always preserved, because the target is built FROM the
// freshly read-back bytes; this is the whole point of "read, change one byte,
// write the same length back".
//
// Mirrors Ic204Coding's caution: refuse an unvetted selector, verify the 0x1C0
// signature, read the current bytes twice and refuse unless they match what the
// operator confirmed, save the original before writing, run the interlock, write
// once, read back, roll the exact original back on mismatch, and only on a clean
// verify restart the cluster (11 01). SecurityAccess and the transport's
// write-enable must already be set up by the caller; the transport additionally
// refuses any 3D lamp write that is not exactly the value armed here first.
class Ic204Lamp {
public:
    static_assert(ITransport::kLampWriteAddr == Ic204Backup::kBase + Ic204Backup::kPreheatOff,
                  "lamp write address must match the read offset");
    static_assert(ITransport::kLampWriteLen == Ic204Backup::kLampLen, "lamp window is 10 bytes");

    struct Request {
        uint8_t                 selector = 0;        // the new byte at 0x0269
        std::array<uint8_t, 10> expectedCurrent{};  // bytes the operator confirmed over
        std::string dir;                             // pre-write file + journal go here
        std::string swTag;                           // tags the file name
        std::function<std::string()> interlock;      // non-empty = reason to stop
        int         settleMs      = 300;
        int         restartWaitMs = 3000;
        bool        dryRun        = false;           // stop before sending anything
    };

    struct Result {
        enum class Status {
            Ok,                       // written and read back equal to target
            NothingToDo,              // 0x0269 already holds the selector
            Rehearsed,                // dry run: every check passed, nothing written
            AbortedBadSelector,       // selector is not one of the vetted values
            AbortedSignature,         // 0x1C0 check failed
            AbortedReadCurrent,       // couldn't read the 10 bytes reliably
            AbortedChanged,           // bytes differ from what the operator confirmed
            AbortedOldBackupFailed,   // couldn't save the old bytes -> never wrote
            AbortedInterlock,         // the last-moment check said stop -> never wrote
            WriteFailed,              // refused, and verified nothing changed
            VerifyFailedRestored,     // read-back wrong, old bytes written back OK
            VerifyFailedNotRestored,  // read-back wrong AND restore failed
            VerifyUnknown,            // write sent, bytes can't be read -> unknown
            LostAfterRestart,         // verified, but the restart lost it
        };
        Status                  status = Status::AbortedSignature;
        std::array<uint8_t, 10> before{};
        std::array<uint8_t, 10> after{};
        std::string             oldBytesPath;
        bool                    resetSent = false;
        std::string             message;
        bool ok() const {
            return status == Status::Ok || status == Status::NothingToDo ||
                   status == Status::Rehearsed;
        }
    };

    Ic204Lamp(UdsClient& uds, Ic204Backup& io) : uds_(uds), io_(io) {}

    Result writeLamp(const Request& req);

    // Save 10 bytes to a timestamped file with a short header. Never overwrites.
    static std::string saveOldBytes(const std::array<uint8_t, 10>& bytes,
                                    const std::string& dir, const std::string& swTag,
                                    const char* kind = "before");

    // Two reads in a row that agree, so a late reply can't pass for the answer.
    std::optional<std::array<uint8_t, 10>> readStable(int attempts, int delayMs);

private:
    static constexpr int kPreWriteReads  = 4;
    static constexpr int kPostWriteReads = 12;
    static constexpr int kPostResetReads = 8;
    static constexpr int kRestoreTries   = 2;    // matches ITransport::kWriteBudget - 1

    Result finish(Result r, Result::Status status, const std::string& message, const Request& req);
    Result restartCluster(Result r, const std::string& verified, const Request& req);

    UdsClient&   uds_;
    Ic204Backup& io_;
};

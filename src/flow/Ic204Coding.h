#pragma once
#include "uds/UdsClient.h"
#include "flow/Ic204Backup.h"
#include "transport/ITransport.h"
#include <array>
#include <string>
#include <cstdint>

// Writes the 9-byte AMG coding window at 0x1D0, and ONLY that window. This is
// the single place in the app that changes the cluster, and it is deliberately
// cautious, matching how the Android app does it:
//
//   1. verify the 0x1C0 signature (confirm we're on IC204),
//   2. read the current 9 bytes,
//   3. refuse if they are neither cleared (all FF) nor a known preset
//      (never overwrite data we don't understand),
//   4. save the current bytes to a file BEFORE writing,
//   5. write the target,
//   6. read the bytes back and compare,
//   7. on mismatch, write the old bytes back and verify the restore.
//
// SecurityAccess (levels 9 and 13) and the transport's write-enable must already
// be set up by the caller; the transport additionally refuses any 3D write that
// is not exactly this window.
class Ic204Coding {
public:
    static_assert(ITransport::kCodingWriteAddr == Ic204Backup::kBase + Ic204Backup::kCodingOff,
                  "coding write address must match the read offset");
    static_assert(ITransport::kCodingWriteLen == 9, "coding window is 9 bytes");

    struct Result {
        enum class Status {
            Ok,                       // written and read back equal to target
            NothingToDo,              // already equal to target
            AbortedSignature,         // 0x1C0 check failed
            AbortedReadCurrent,       // couldn't read the current 9 bytes
            AbortedUnrecognized,      // current bytes are not FF and not a known preset
            AbortedOldBackupFailed,   // couldn't save the old bytes -> never wrote
            WriteFailed,              // the write itself was rejected / no response
            VerifyFailedRestored,     // read-back wrong, old bytes written back OK
            VerifyFailedNotRestored,  // read-back wrong AND restore failed (worst case)
        };
        Status                 status = Status::AbortedSignature;
        std::array<uint8_t, 9> before{};
        std::array<uint8_t, 9> after{};        // read-back after the write
        std::string            oldBytesPath;   // where the pre-write bytes were saved
        std::string            message;
        bool ok() const { return status == Status::Ok || status == Status::NothingToDo; }
    };

    Ic204Coding(UdsClient& uds, Ic204Backup& io) : uds_(uds), io_(io) {}

    // `dir` is where the pre-write byte file is saved; `swTag` tags its name.
    Result writeCoding(const std::array<uint8_t, 9>& target,
                       const std::string& dir, const std::string& swTag);

    // Save 9 bytes to a timestamped file with a short header. Returns the path.
    // `kind` tags the filename/header: "before" for a pre-write snapshot (the
    // default, used by writeCoding) or e.g. "saved" for a standalone backup.
    static std::string saveOldBytes(const std::array<uint8_t, 9>& bytes,
                                    const std::string& dir, const std::string& swTag,
                                    const char* kind = "before");

private:
    std::array<uint8_t, 9> readCoding(bool& ok);
    UdsClient&   uds_;
    Ic204Backup& io_;
};

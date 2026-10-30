#pragma once
#include "flow/ClusterVariants.h"
#include <array>
#include <cctype>
#include <string>

// Everything that must be true before a write may start, in one place, so the
// panel and the worker can't disagree. Pure logic: nothing here talks to a car.
namespace writegate {

// At the adapter (OBD pin 16). Below the floor a cluster can reset mid-write;
// above the ceiling something is wrong with the supply (a jump pack, say).
constexpr float kMinVolts = 12.2f;
constexpr float kMaxVolts = 15.5f;

// Unknown (negative) is not OK: a reading that can't be taken proves nothing.
inline bool voltsOk(float v) { return v >= kMinVolts && v <= kMaxVolts; }

struct State {
    bool  connected          = false;
    bool  checklist          = false;
    bool  swIdentified       = false; // this connection
    bool  backupCoversCoding = false; // this connection, and 0x1D0 was really read
    bool  probed             = false;
    bool  currentRecognized  = false;
    bool  addressesCluster   = false;
    float volts              = -1.0f;
    bool  armed              = false;
    bool  restore            = false; // restore may replace unrecognized bytes
};

// What stops a write right now; nullptr if nothing does.
inline const char* blocker(const State& s) {
    if (!s.connected)          return "Not connected.";
    if (!s.checklist)          return "Confirm the vehicle checklist first.";
    if (!s.addressesCluster)   return "Writing needs the cluster's CAN ids (60A/481).";
    if (!s.swIdentified)       return "Identify the SW on this connection first.";
    if (!s.backupCoversCoding) return "Back up 0x1D0 on this connection first (a partial backup "
                                      "that skipped 0x1D0 doesn't count).";
    if (!s.probed)             return "Probe 0x1D0 first.";
    if (!s.currentRecognized && !s.restore)
                               return "0x1D0 holds unrecognized bytes; only a restore can replace them.";
    if (!voltsOk(s.volts))     return "Battery must read 12.2-15.5 V at the adapter (connect a "
                                      "charger; ignition on).";
    if (!s.armed)              return "Writing is not armed.";
    return nullptr;
}

// The 10-digit SW number in a saved file's name, or "" if it has none.
inline std::string swTagOf(const std::string& fileName) {
    std::string run;
    for (size_t i = 0; i <= fileName.size(); ++i) {
        if (i < fileName.size() && std::isdigit((unsigned char)fileName[i])) { run += fileName[i]; continue; }
        if (run.size() == 10) return run;
        run.clear();
    }
    return {};
}

// Why a saved file can't be restored to this cluster; "" if it can.
inline std::string restoreFileProblem(const std::array<uint8_t, 9>& bytes,
                                      const std::string& fileName, const std::string& sw) {
    if (!variants::isRecognized(bytes))
        return "The file's bytes are not cleared or a known preset, so they can't be written.";
    std::string tag = swTagOf(fileName);
    if (!tag.empty() && tag != sw)
        return "This file was saved from SW " + tag + ", but this cluster is SW " + sw + ".";
    return {};
}

} // namespace writegate

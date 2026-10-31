#pragma once
#include "flow/ClusterVariants.h"
#include <array>
#include <cctype>
#include <string>

// Everything that must be true before a write may start, in one place, so the
// panel and the worker can't disagree. Pure logic: nothing here talks to a car.
namespace writegate {

// At the adapter (OBD pin 16). With the ignition on, a battery alone sits below
// the default floor, so it measures that a charger really is connected rather
// than taking the checklist's word for it. The operator can lower or raise the
// floor, but never below kLowestMinVolts. Above the ceiling something is wrong
// with the supply (a jump pack, say).
constexpr float kDefaultMinVolts = 12.8f;
constexpr float kLowestMinVolts  = 12.0f;
constexpr float kHighestMinVolts = 15.0f;
constexpr float kMaxVolts        = 15.5f;

// How long a confirmation stays good: the car may not be as it was when ticked.
constexpr long long kArmTtlMs       = 2 * 60 * 1000;
constexpr long long kChecklistTtlMs = 15 * 60 * 1000;
inline bool expired(long long nowMs, long long sinceMs, long long ttlMs) {
    return nowMs - sinceMs >= ttlMs;
}

// Unknown (negative) is not OK: a reading that can't be taken proves nothing.
inline bool voltsOk(float v, float minVolts = kDefaultMinVolts) {
    return v >= (minVolts < kLowestMinVolts ? kLowestMinVolts : minVolts) && v <= kMaxVolts;
}

struct State {
    bool  connected          = false;
    bool  checklist          = false;
    bool  swIdentified       = false; // this connection
    bool  backupCoversCoding = false; // this connection, and 0x1D0 was really read
    bool  fullBackup         = false; // this connection, a full-EEPROM read
    bool  rehearsed          = false; // a dry run passed for this exact change
    bool  probed             = false;
    bool  currentRecognized  = false;
    bool  addressesCluster   = false;
    bool  adapterCanWrite    = false;
    float volts              = -1.0f;
    float minVolts           = kDefaultMinVolts;
    bool  armed              = false;
    bool  restore            = false; // recovery: fewer steps, and may replace
                                      // unrecognized bytes
};

// What stops a write right now; nullptr if nothing does.
inline const char* blocker(const State& s) {
    if (!s.connected)          return "Not connected.";
    if (!s.checklist)          return "Confirm the vehicle checklist first.";
    if (!s.addressesCluster)   return "Writing needs the cluster's CAN ids (60A/481).";
    if (!s.adapterCanWrite)    return "Writing needs an OpenPort 2.0: an ELM327 can't be trusted "
                                      "to send it intact.";
    if (!s.swIdentified)       return "Identify the SW on this connection first.";
    if (!s.backupCoversCoding) return "Back up 0x1D0 on this connection first (a partial backup "
                                      "that skipped 0x1D0 doesn't count).";
    // A full EEPROM backup is recommended but not required: the 0x1D0 window the
    // write touches is already backed up above (backupCoversCoding), plus the
    // original and pre-write saves, so the bytes being changed are recoverable.
    if (!s.probed)             return "Probe 0x1D0 first.";
    if (!s.currentRecognized && !s.restore)
                               return "0x1D0 holds unrecognized bytes; only a restore can replace them.";
    if (!voltsOk(s.volts, s.minVolts))
                               return "Battery is outside the limits in the write panel (connect "
                                      "a charger; ignition on).";
    if (!s.rehearsed && !s.restore)
                               return "Rehearse this write first.";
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

// This app's own 9-byte backup, taken from a cluster with this SW? Its bytes are
// that cluster's own, so they may go back even if they aren't in the preset table.
inline bool isOwnBackup(const std::string& fileName, const std::string& sw) {
    return fileName.rfind("ic204_0x1D0_", 0) == 0 && !sw.empty() && swTagOf(fileName) == sw;
}

// Why a saved file can't be restored to this cluster; "" if it can.
inline std::string restoreFileProblem(const std::array<uint8_t, 9>& bytes,
                                      const std::string& fileName, const std::string& sw) {
    if (!variants::isRecognized(bytes) && !isOwnBackup(fileName, sw))
        return "The file's bytes are not cleared or a known preset, and it isn't this cluster's "
               "own backup, so they can't be written.";
    std::string tag = swTagOf(fileName);
    if (!tag.empty() && tag != sw)
        return "This file was saved from SW " + tag + ", but this cluster is SW " + sw + ".";
    return {};
}

} // namespace writegate

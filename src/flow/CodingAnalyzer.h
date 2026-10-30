#pragma once
#include "flow/Ic204Backup.h"
#include "flow/ClusterVariants.h"
#include <array>
#include <string>
#include <vector>
#include <optional>
#include <cstdint>

// Read-only coding probe. Reads the 9-byte window at 0x1D0, classifies the
// current state, and — against a chosen target preset — reports exactly which
// byte offsets would need to change. It NEVER writes; it only tells you what a
// write would need to be, which is the whole point of this build.
class CodingAnalyzer {
public:
    struct Result {
        bool                   read = false;
        std::array<uint8_t, 9> current{};         // live bytes at 0x1D0
        std::string            stateLabel;         // "OFF (clean FF)" / preset / "UNRECOGNIZED"
        std::optional<std::string> matchedPreset;  // non-null if current matches a preset

        // Against the chosen target:
        std::string            targetLabel;
        std::array<uint8_t, 9> target{};
        std::vector<int>       diffOffsets;        // offsets within 0x1D0 that differ
        int                    diffCount = 0;
    };

    explicit CodingAnalyzer(Ic204Backup& io) : io_(io) {}

    // Probe current coding and compute the diff toward target preset `targetLabel`.
    Result probe(const std::string& targetLabel, const std::array<uint8_t, 9>& target);

    // Format a one-line human summary of what a (future) write would change.
    static std::string summarize(const Result& r);

private:
    Ic204Backup& io_;
};

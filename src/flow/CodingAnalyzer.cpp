#include "flow/CodingAnalyzer.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <cstdio>

CodingAnalyzer::Result CodingAnalyzer::probe(const std::string& targetLabel) {
    Result r;
    auto data = io_.readBytes(Ic204Backup::kCodingOff, 9);
    if (data.size() < 9) {
        Log::instance().error("Coding probe: could not read 9 bytes at 0x01D0.");
        return r;
    }
    r.read = true;
    for (int i = 0; i < 9; ++i) r.current[i] = data[i];
    Log::instance().info("  0x01D0 (9 bytes): " + hexu::toHex(data));

    // Classify current state.
    if (variants::isAllFF(r.current)) {
        r.stateLabel = "OFF (clean FF)";
    } else if (auto ms = variants::matchAll(r.current); !ms.empty()) {
        std::string names;
        for (size_t i = 0; i < ms.size(); ++i) names += (i ? " / " : "") + ms[i]->label;
        r.stateLabel = "ON — " + names;
        if (ms.size() > 1) r.stateLabel += " (identical bytes, can't tell apart)";
        r.matchedPreset = ms.front()->label;
    } else {
        r.stateLabel = "UNRECOGNIZED";
        Log::instance().warn("  0x01D0 holds data matching no known preset. A real "
                             "write tool would refuse here for safety.");
    }
    Log::instance().info("  Current state: " + r.stateLabel);

    // Compute diff toward target.
    const auto* tgt = variants::byLabel(targetLabel);
    if (!tgt) {
        Log::instance().warn("  Target preset '" + targetLabel + "' not found; diff skipped.");
        return r;
    }
    r.targetLabel = tgt->label;
    r.target      = tgt->bytes;
    for (int i = 0; i < 9; ++i)
        if (r.current[i] != r.target[i]) { r.diffOffsets.push_back(i); r.diffCount++; }

    Log::instance().info("  Target " + tgt->label + ": " +
                         hexu::toHex(std::vector<uint8_t>(r.target.begin(), r.target.end())));
    Log::instance().good("  " + summarize(r));
    return r;
}

std::string CodingAnalyzer::summarize(const Result& r) {
    if (r.targetLabel.empty()) return "No target selected.";
    if (r.diffCount == 0) return "Already matches target '" + r.targetLabel + "' — nothing to change.";
    std::string s = "To reach '" + r.targetLabel + "', " + std::to_string(r.diffCount) +
                    " byte(s) would change at 0x01D0 offset(s): ";
    for (size_t i = 0; i < r.diffOffsets.size(); ++i) {
        int off = r.diffOffsets[i];
        char b[48];
        std::snprintf(b, sizeof(b), "+%d (%02X->%02X)", off, r.current[off], r.target[off]);
        s += b;
        if (i + 1 < r.diffOffsets.size()) s += ", ";
    }
    return s;
}

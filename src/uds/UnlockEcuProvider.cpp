#include "uds/UnlockEcuProvider.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <algorithm>
#include <vector>

std::optional<std::array<uint8_t, 8>> UnlockEcuProvider::computeKey(const SeedKeyRequest& req) {
    // sw must be the 10-digit part number; the embedded table is keyed by it.
    if (req.sw.size() != 10 ||
        !std::all_of(req.sw.begin(), req.sw.end(), [](char c){ return c >= '0' && c <= '9'; })) {
        Log::instance().error("UnlockECU: need a 10-digit SW (run Identify first).");
        return std::nullopt;
    }

    auto salt = ic204::findSalt(req.sw, req.level);
    if (!salt) {
        if (!ic204::isSupported(req.sw))
            Log::instance().error("UnlockECU: SW " + req.sw +
                                  " is not in the embedded IC204 table; use manual key entry.");
        else
            Log::instance().error("UnlockECU: SW " + req.sw + " has no salt for level " +
                                  std::to_string(req.level) + ".");
        return std::nullopt;
    }

    auto key = ic204::computeKey(req.seed, *salt, req.level);
    if (!key) {
        Log::instance().error("UnlockECU: level " + std::to_string(req.level) +
                              " is outside the IC204 algorithm's range.");
        return std::nullopt;
    }

    Log::instance().info("UnlockECU: key computed in-process for IC204_" + req.sw +
                         " level " + std::to_string(req.level) + ".");
    return key;
}

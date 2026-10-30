#pragma once
#include "uds/SeedKeyProvider.h"
#include "uds/Ic204KeyAlgo.h"

// Seed->key for the IC204 cluster, computed in-process from the embedded
// UnlockECU IC204 algorithm and salt table (ported from jglim/UnlockECU). There
// is no external console and no db.json to point at: the needed salt is detected
// automatically from the cluster's identified SW and the UDS access level.
//
// This never writes to the car; it only turns a seed into a key. The cluster
// still has the final say: a wrong key is simply rejected over UDS.
class UnlockEcuProvider : public ISeedKeyProvider {
public:
    UnlockEcuProvider() = default;

    // Looks up the salt for req.sw / req.level and computes the key. Returns
    // nullopt (and logs why) if the SW is not in the embedded table, the level
    // is unsupported, or the request is malformed.
    std::optional<std::array<uint8_t, 8>> computeKey(const SeedKeyRequest& req) override;
};

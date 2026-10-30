#pragma once
#include "uds/SeedKeyProvider.h"
#include <string>

// Seed->key via jglim/UnlockECU's console build (ConsoleUnlockECU), which has a
// native IC204 provider. The key algorithm stays entirely inside UnlockECU; this
// app only runs it and reads the key back. Invoked as:
//
//   <exe> -d <db.json> -n IC204_<sw> -l <level> -s <seedHex>
//
// which prints the key hex on stdout, or a line containing "exception" on
// failure. The child is started with fork/exec (no shell), so the seed and paths
// are passed as literal argv entries and cannot be interpreted as commands.
//
// This never writes to the car; it only turns a seed into a key. The cluster
// still has the final say: a wrong key is simply rejected over UDS.
class UnlockEcuProvider : public ISeedKeyProvider {
public:
    UnlockEcuProvider(std::string exePath, std::string dbPath)
        : exe_(std::move(exePath)), db_(std::move(dbPath)) {}

    std::optional<std::array<uint8_t, 8>> computeKey(const SeedKeyRequest& req) override;

    // Exposed for tests: parse the console's stdout into 8 key bytes.
    static std::optional<std::array<uint8_t, 8>> parseKey(const std::string& stdoutText);

private:
    static constexpr int kTimeoutSec = 15;
    std::string exe_;
    std::string db_;
};

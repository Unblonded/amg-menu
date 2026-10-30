#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>

// IC204 seed->key, ported natively from jglim/UnlockECU's IC204 provider so the
// key is computed in-process: no external console, no db.json on disk. The
// algorithm is self-contained and needs only the 8-byte per-level "Salt" that
// used to live in db.json; those salts are embedded (see Ic204SaltTable).
//
// This never touches the car. It only turns a seed into a key; the cluster still
// has the final say, and a wrong key is simply rejected over UDS.
namespace ic204 {

// Compute the 8-byte key for an 8-byte seed and an 8-byte salt at a UDS access
// level (the SecurityAccess request sub-function: 1, 3, 9 or 13). Returns
// nullopt only if the level is outside the algorithm's 1..7 internal range.
std::optional<std::array<uint8_t, 8>> computeKey(const std::array<uint8_t, 8>& seed,
                                                 const std::array<uint8_t, 8>& salt,
                                                 int udsLevel);

// The embedded salt for a 10-digit SW part number at a UDS access level, or
// nullopt if that (SW, level) pair is not in the table.
std::optional<std::array<uint8_t, 8>> findSalt(const std::string& sw, int udsLevel);

// True if the table has any salt for this SW (i.e. this cluster is covered).
bool isSupported(const std::string& sw);

// Number of distinct SW part numbers the embedded table covers.
std::size_t supportedSwCount();

// Total number of (SW, level) salt entries in the embedded table.
std::size_t saltEntryCount();

}  // namespace ic204

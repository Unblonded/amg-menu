#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

// SecurityAccess (UDS 0x27) requires answering a fresh random seed with a
// computed key. That key routine is ECU-proprietary and licensed, so this app
// does NOT embed one. Instead the unlock flow asks an external provider.
//
// The shipped provider is ManualSeedKeyProvider: it surfaces the live seed to
// the UI and waits for the operator to paste in the key produced by whatever
// tool they are licensed to use. Anyone who has their own key routine can
// implement this interface and register it instead.
struct SeedKeyRequest {
    int                       level;  // internal access level (e.g. 9, 13)
    std::array<uint8_t, 8>    seed;   // seed bytes returned by the ECU
    std::string               sw;     // identified SW block, for context
};

class ISeedKeyProvider {
public:
    virtual ~ISeedKeyProvider() = default;

    // Return the 8-byte key for this seed, or std::nullopt to abort the unlock.
    // May block (e.g. waiting on operator input); callers run it off the UI thread.
    virtual std::optional<std::array<uint8_t, 8>> computeKey(const SeedKeyRequest& req) = 0;
};

// A provider backed by a callback — used to bridge to the UI's manual key entry.
class CallbackSeedKeyProvider : public ISeedKeyProvider {
public:
    using Fn = std::function<std::optional<std::array<uint8_t, 8>>(const SeedKeyRequest&)>;
    explicit CallbackSeedKeyProvider(Fn fn) : fn_(std::move(fn)) {}
    std::optional<std::array<uint8_t, 8>> computeKey(const SeedKeyRequest& req) override {
        return fn_ ? fn_(req) : std::nullopt;
    }
private:
    Fn fn_;
};

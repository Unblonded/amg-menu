#pragma once
#include <vector>
#include <string>
#include <cstdint>

// Abstraction over a diagnostic adapter. A transport takes a raw UDS service
// request as a hex string (e.g. "2314100001D009") and returns the assembled
// response bytes ([SID, data...]) with the CAN / ISO-TP wrapper already removed.
// Empty vector means no/!invalid response.
//
// Two implementations exist: Elm327 (AT-command ELM clones) and OpenPort
// (Tactrix OpenPort 2.0, native "ar" protocol). UdsClient talks only to this.
class ITransport {
public:
    virtual ~ITransport() = default;
    virtual std::vector<uint8_t> request(const std::string& hexPdu, int timeoutMs = 2000) = 0;
    virtual bool isConnected() const = 0;
    virtual void disconnect() = 0;
    virtual const char* name() const = 0;
};

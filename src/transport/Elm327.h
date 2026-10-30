#pragma once
#include "transport/SerialPort.h"
#include "transport/ITransport.h"
#include <string>
#include <vector>
#include <cstdint>

// Thin ELM327 driver. Handles AT setup and ISO-TP framing is delegated to the
// adapter (ELM auto-assembles multi-frame CAN responses). We speak raw hex
// service PDUs and get hex response PDUs back.
//
// Nothing here writes to the ECU on its own — it is a dumb pipe used by
// UdsClient. The AMG app this models targets the IC204 on the chassis CAN
// (physical request id 0x747 / response 0x7xx), configurable below.
class Elm327 : public ITransport {
public:
    struct Config {
        std::string txHeader = "747";   // physical request CAN id to the IC204
        std::string rxFilter = "7CF";   // expected response id (set via ATCRA)
        bool        useCanFlowControl = true;
    };

    bool connect(const std::string& device, int baud, const Config& cfg);
    void disconnect() override;
    bool isConnected() const override { return port_.isOpen(); }
    const char* name() const override { return "ELM327"; }

    // Send a raw service request (hex string, e.g. "2214100001D009"); returns the
    // assembled response bytes (service id + data) with the CAN/ISO-TP wrapper
    // already stripped by the ELM. Empty vector on timeout / adapter error.
    std::vector<uint8_t> request(const std::string& hexPdu, int timeoutMs = 2000) override;

    // Raw AT command helper (returns the textual reply lines joined).
    std::string at(const std::string& cmd, int timeoutMs = 1500);

    const Config& config() const { return cfg_; }
    void setResponseTimeout(int ms) { defaultTimeoutMs_ = ms; }

private:
    // Read until the ELM prompt '>' or timeout. Returns raw ASCII.
    std::string readUntilPrompt(int timeoutMs);
    static std::vector<uint8_t> parseHexResponse(const std::string& raw);

    SerialPort  port_;
    Config      cfg_;
    int         defaultTimeoutMs_ = 2000;
};

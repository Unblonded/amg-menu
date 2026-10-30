#pragma once
#include "transport/SerialPort.h"
#include "transport/ITransport.h"
#include <string>
#include <vector>
#include <cstdint>
#include <mutex>

// Thin ELM327 driver. Handles AT setup and ISO-TP framing is delegated to the
// adapter (ELM auto-assembles multi-frame CAN responses). We speak raw hex
// service PDUs and get hex response PDUs back.
//
// Nothing here writes to the ECU on its own — it is a dumb pipe used by
// UdsClient, and like OpenPort it refuses any non-read service before sending.
// Default ids match the OpenPort path (request 0x60A / response 0x481): both
// adapters sit on the same OBD CAN bus, so the cluster answers the same ids
// whichever one is plugged in. Configurable below.
class Elm327 : public ITransport {
public:
    struct Config {
        std::string txHeader = "60A";   // physical request CAN id to the IC204
        std::string rxFilter = "481";   // expected response id (set via ATCRA)
        bool        useCanFlowControl = true;
    };

    bool connect(const std::string& device, int baud, const Config& cfg);
    void disconnect() override;
    bool isConnected() const override { return port_.isOpen(); }
    const char* name() const override { return "ELM327"; }
    bool targetsCluster() const override;
    // The coding write is 16 bytes, so it needs ISO-TP on the way out. Genuine
    // ELM327s refuse that and clones vary, some cutting the message short, so a
    // write is never trusted to this adapter. Reads and backups are fine.
    bool supportsWrite() const override { return false; }
    // "ATRV" -> e.g. "12.6V".
    std::optional<double> batteryVoltage() override;

    // Send a raw service request (hex string, e.g. "2214100001D009"); returns the
    // assembled response bytes (service id + data) with the CAN/ISO-TP wrapper
    // already stripped by the ELM. Empty vector on timeout / adapter error.
    std::vector<uint8_t> request(const std::string& hexPdu, int timeoutMs = 2000) override;

    const Config& config() const { return cfg_; }
    void setResponseTimeout(int ms) { defaultTimeoutMs_ = ms; }

private:
    // Raw AT command helper (returns the textual reply lines joined). Private on
    // purpose: it bypasses the read-only allowlist, so only fixed setup
    // commands built in this file may go through it.
    std::string at(const std::string& cmd, int timeoutMs = 1500, bool quiet = false);
    // at() for setup the link depends on: true only if the adapter replied OK.
    bool atOk(const std::string& cmd);
    static std::optional<double> parseVolts(const std::string& reply);
    // Discard any bytes still arriving from an earlier command so a late reply
    // can't be taken as the answer to the next one.
    void drainInput();
    // Read until the ELM prompt '>' or timeout. Returns raw ASCII.
    std::string readUntilPrompt(int timeoutMs);
    // One request/response round trip (no pending handling).
    std::vector<uint8_t> exchange(const std::string& hexPdu, int timeoutMs);
    // Frames from any CAN id but `rxId` are ignored.
    static std::vector<uint8_t> parseHexResponse(const std::string& raw, const std::string& rxId);

    SerialPort  port_;
    // Serialises request()/batteryVoltage() from the worker and the voltage
    // poller. Recursive because request() and connect() call at().
    std::recursive_mutex ioLock_;
    Config      cfg_;
    int         defaultTimeoutMs_ = 2000;
    static constexpr int kPendingRetries = 3;
};

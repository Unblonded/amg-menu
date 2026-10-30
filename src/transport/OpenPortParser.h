#pragma once
#include <vector>
#include <string>
#include <cstdint>
#include <functional>

// Port of the Tactrix OpenPort 2.0 "ar" stream parser. The adapter emits a mix
// of ASCII status lines (e.g. "ari ...", "aro", "arf 0") and binary packets.
// Frames are resynchronised on the ASCII prefix 'a''r'. A binary packet is:
//   'a' 'r' <chDigit '3'..'6'> <len> <type> <payload[len-1]>
// Anything else up to a '\n' is a text line.
class OpenPortParser {
public:
    struct Item {
        enum class Kind { None, Text, Packet };
        Kind                 kind = Kind::None;
        std::string          line;              // Text
        int                  channel = 0;       // Packet (3..6)
        int                  type    = 0;       // Packet
        std::vector<uint8_t> payload;           // Packet
    };

    using SkipFn = std::function<void(const std::vector<uint8_t>&)>;
    explicit OpenPortParser(SkipFn onSkipped = nullptr) : onSkipped_(std::move(onSkipped)) {}

    void feed(const uint8_t* data, int n);
    Item poll();
    size_t pending() const { return buf_.size(); }

private:
    void syncToAr();
    void skip(int n);
    void consume(int n);

    std::vector<uint8_t> buf_;
    SkipFn               onSkipped_;
};

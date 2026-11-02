#pragma once
#include <string>
#include <vector>
#include <cstdint>

// Read-only loader for Mercedes CBF ("Caesar" container) description files.
//
// A full CBF is a complex ODX-like diagnostic database; decoding every table is
// out of scope for this probe build. What we need from it here is modest and
// achievable: load the file, confirm it looks like a CBF, and extract the
// embedded ASCII identifiers (ECU names, CBF name, SW part-number strings).
// Those let the app cross-check the SW block it reads from the car against the
// description file the operator loaded. Nothing is written back to the file.
class CbfFile {
public:
    struct Info {
        std::string path;
        size_t      sizeBytes = 0;
        bool        looksLikeCbf = false;
        std::string cbfName;                 // ECU name, else the file name
        std::string version;                 // e.g. IC_204.6.1.14, may be empty
        size_t      variantCount = 0;        // ECU variants the file describes
        std::string summary;                 // one line, for the UI and the log
        std::vector<std::string> identifiers; // candidate SW part numbers (10-digit)
        std::vector<std::string> strings;     // notable ASCII strings (for display)
    };

    bool load(const std::string& path);
    const Info& info() const { return info_; }
    bool loaded() const { return info_.looksLikeCbf || info_.sizeBytes > 0; }

    // True if the given 10-digit SW appears among the file's identifiers.
    bool hasIdentifier(const std::string& sw) const;

private:
    Info info_;
};

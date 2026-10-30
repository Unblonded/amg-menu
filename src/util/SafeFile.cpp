#include "util/SafeFile.h"
#include "util/Log.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

#if defined(_WIN32)
#include <io.h>
static int syncFile(FILE* f) { return ::_commit(::_fileno(f)); }
static void ownerOnly(FILE*) {}
#else
#include <sys/stat.h>
#include <unistd.h>
static int syncFile(FILE* f) { return ::fsync(::fileno(f)); }
// A dump holds what's in the car's EEPROM: not for other users of the machine.
static void ownerOnly(FILE* f) { ::fchmod(::fileno(f), 0600); }
#endif

namespace safefile {

std::string freshPath(const std::string& base, const std::string& ext) {
    std::error_code ec;
    std::string path = base + ext;
    for (int i = 2; std::filesystem::exists(path, ec); ++i)
        path = base + "_" + std::to_string(i) + ext;
    return path;
}

bool writeNew(const std::string& path, const uint8_t* data, size_t size) {
    FILE* f = std::fopen(path.c_str(), "wbx");
    if (!f) { Log::instance().error("Could not create " + path); return false; }
    ownerOnly(f);
    bool ok = std::fwrite(data, 1, size, f) == size && std::fflush(f) == 0 && syncFile(f) == 0;
    ok = std::fclose(f) == 0 && ok;
    if (!ok) { Log::instance().error("Write failed (disk full?): " + path); return false; }

    std::ifstream in(path, std::ios::binary);
    std::vector<char> back((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (back.size() != size || (size && std::memcmp(back.data(), data, size) != 0)) {
        Log::instance().error("Read-back of the saved file did not match: " + path);
        return false;
    }
    return true;
}

bool appendLine(const std::string& path, const std::string& line) {
    FILE* f = std::fopen(path.c_str(), "ab");
    if (!f) { Log::instance().error("Could not open " + path); return false; }
    ownerOnly(f);
    std::string out = line + "\n";
    bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size() &&
              std::fflush(f) == 0 && syncFile(f) == 0;
    ok = std::fclose(f) == 0 && ok;
    if (!ok) Log::instance().error("Write failed: " + path);
    return ok;
}

} // namespace safefile

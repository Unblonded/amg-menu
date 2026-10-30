#include "util/ExePath.h"
#include <cstdlib>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <cstdint>
#elif defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#include <limits.h>
#endif

namespace exepath {

static std::string parentOf(const std::string& path) {
    auto slash = path.find_last_of("/\\");
    if (slash == std::string::npos) return ".";
    if (slash == 0) return path.substr(0, 1);   // root
    return path.substr(0, slash);
}

std::string dir() {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);        // first call reports the length
    std::vector<char> buf(size + 1, 0);
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return ".";
    return parentOf(buf.data());
#elif defined(_WIN32)
    std::vector<char> buf(MAX_PATH);
    DWORD n = GetModuleFileNameA(nullptr, buf.data(), (DWORD)buf.size());
    if (n == 0 || n >= buf.size()) return ".";
    return parentOf(std::string(buf.data(), n));
#else
    std::vector<char> buf(PATH_MAX);
    ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    if (n <= 0) return ".";
    buf[n] = '\0';
    return parentOf(buf.data());
#endif
}

std::string dataDirFor(const std::string& exeDir, const std::string& home) {
    const std::string bundled = ".app/Contents/MacOS";
    bool inApp = exeDir.size() >= bundled.size() &&
                 exeDir.compare(exeDir.size() - bundled.size(), bundled.size(), bundled) == 0;
    if (!inApp || home.empty()) return exeDir;
    return home + "/amg-menu";
}

std::string dataDir() {
    const char* home = std::getenv("HOME");
    return dataDirFor(dir(), home ? home : "");
}

} // namespace exepath

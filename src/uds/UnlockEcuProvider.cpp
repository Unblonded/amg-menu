#include "uds/UnlockEcuProvider.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <algorithm>
#include <cctype>

#if !defined(_WIN32)
#include <unistd.h>
#include <sys/wait.h>
#include <cstring>
#include <vector>
#endif

std::optional<std::array<uint8_t, 8>> UnlockEcuProvider::parseKey(const std::string& out) {
    std::string clean;
    for (char c : out) if (!std::isspace((unsigned char)c)) clean.push_back(c);
    // A clean run prints exactly the key hex. Anything else (including the
    // tool's "UnlockECU exception: ..." messages) must not be read as a key.
    std::string low = clean;
    std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c){ return std::tolower(c); });
    if (low.find("exception") != std::string::npos) return std::nullopt;
    auto bytes = hexu::fromHex(clean);
    if (bytes.size() != 8) return std::nullopt;
    std::array<uint8_t, 8> key{};
    std::copy(bytes.begin(), bytes.end(), key.begin());
    return key;
}

#if defined(_WIN32)
std::optional<std::array<uint8_t, 8>> UnlockEcuProvider::computeKey(const SeedKeyRequest&) {
    Log::instance().error("UnlockECU auto-key is not wired on Windows; use manual key entry.");
    return std::nullopt;
}
#else
std::optional<std::array<uint8_t, 8>> UnlockEcuProvider::computeKey(const SeedKeyRequest& req) {
    if (exe_.empty() || db_.empty()) {
        Log::instance().error("UnlockECU: set the console path and db.json path first.");
        return std::nullopt;
    }
    // sw must be the 10-digit part number; the ecu name is IC204_<sw>.
    if (req.sw.size() != 10 ||
        !std::all_of(req.sw.begin(), req.sw.end(), [](char c){ return c >= '0' && c <= '9'; })) {
        Log::instance().error("UnlockECU: need a 10-digit SW (run Identify first).");
        return std::nullopt;
    }
    std::string name = "IC204_" + req.sw;
    std::string seedHex = hexu::toHex(std::vector<uint8_t>(req.seed.begin(), req.seed.end()), false);
    std::string level = std::to_string(req.level);

    int fds[2];
    if (::pipe(fds) != 0) { Log::instance().error("UnlockECU: pipe() failed."); return std::nullopt; }

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(fds[0]); ::close(fds[1]);
        Log::instance().error("UnlockECU: fork() failed.");
        return std::nullopt;
    }
    if (pid == 0) {
        // Child: stdout -> pipe, then exec. No shell is involved, so every
        // argument below is passed literally.
        ::dup2(fds[1], STDOUT_FILENO);
        ::close(fds[0]); ::close(fds[1]);
        const char* argv[] = { exe_.c_str(), "-d", db_.c_str(), "-n", name.c_str(),
                               "-l", level.c_str(), "-s", seedHex.c_str(), nullptr };
        ::execv(exe_.c_str(), const_cast<char* const*>(argv));
        ::execvp(exe_.c_str(), const_cast<char* const*>(argv));   // fall back to PATH
        _exit(127);
    }

    ::close(fds[1]);
    std::string out;
    char buf[256];
    ssize_t n;
    while ((n = ::read(fds[0], buf, sizeof(buf))) > 0) out.append(buf, n);
    ::close(fds[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);

    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        Log::instance().error("UnlockECU: could not run '" + exe_ + "' (not found / not executable).");
        return std::nullopt;
    }
    auto key = parseKey(out);
    if (!key) {
        std::string trimmed = out;
        trimmed.erase(std::remove(trimmed.begin(), trimmed.end(), '\n'), trimmed.end());
        Log::instance().error("UnlockECU: no key returned. Tool said: " +
                              (trimmed.empty() ? std::string("(nothing)") : trimmed));
    }
    return key;
}
#endif

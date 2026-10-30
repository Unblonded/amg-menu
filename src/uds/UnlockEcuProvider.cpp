#include "uds/UnlockEcuProvider.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <algorithm>
#include <cctype>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <chrono>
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
    // Absolute only: a bare name would run whatever the PATH or the current folder
    // happens to hold, with the seed and the right to answer it.
    if (exe_[0] != '/') {
        Log::instance().error("UnlockECU: the console path must be a full path.");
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
        _exit(127);
    }

    ::close(fds[1]);
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    // A hung tool must not hold the session open for ever: the seed has a short
    // life anyway. Bounded in size too, since only a short hex key is expected.
    std::string out;
    char buf[256];
    bool timedOut = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kTimeoutSec);
    while (out.size() < 4096) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now()).count();
        pollfd pfd{fds[0], POLLIN, 0};
        if (left <= 0 || ::poll(&pfd, 1, (int)left) <= 0) { timedOut = true; break; }
        ssize_t n = ::read(fds[0], buf, sizeof(buf));
        if (n <= 0) break;
        out.append(buf, n);
    }
    ::close(fds[0]);
    if (timedOut) ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);

    if (timedOut) {
        Log::instance().error("UnlockECU: timed out after " + std::to_string(kTimeoutSec) + " s.");
        return std::nullopt;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        Log::instance().error("UnlockECU: could not run '" + exe_ + "' (not found / not executable).");
        return std::nullopt;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        Log::instance().error("UnlockECU: the tool failed, so its output was not used as a key.");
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

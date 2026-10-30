#pragma once
#include <string>
#include <vector>
#include <mutex>
#include <cstdint>

// Thread-safe ring-buffer log. The worker thread appends; the UI thread
// snapshots for rendering. Kept deliberately tiny and lock-guarded so the
// background backup/probe task can log freely without racing the renderer.
class Log {
public:
    enum class Level { Info, Good, Warn, Error, Rx, Tx };

    struct Entry {
        Level       level;
        std::string text;
        double      t; // seconds since app start
    };

    static Log& instance();

    void line(Level lvl, const std::string& text);
    void info(const std::string& s)  { line(Level::Info, s); }
    void good(const std::string& s)  { line(Level::Good, s); }
    void warn(const std::string& s)  { line(Level::Warn, s); }
    void error(const std::string& s) { line(Level::Error, s); }
    void tx(const std::string& s)    { line(Level::Tx, s); }
    void rx(const std::string& s)    { line(Level::Rx, s); }

    // Copy out for rendering (UI thread).
    std::vector<Entry> snapshot();
    void clear();

private:
    Log() = default;
    std::mutex         mtx_;
    std::vector<Entry> entries_;
    double             start_ = 0.0;
    static constexpr size_t kMax = 5000;
};

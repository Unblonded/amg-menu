#include "util/Log.h"
#include <chrono>

static double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

Log& Log::instance() {
    static Log inst;
    if (inst.start_ == 0.0) inst.start_ = now_seconds();
    return inst;
}

void Log::line(Level lvl, const std::string& text) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (start_ == 0.0) start_ = now_seconds();
    entries_.push_back(Entry{lvl, text, now_seconds() - start_});
    if (entries_.size() > kMax)
        entries_.erase(entries_.begin(), entries_.begin() + (entries_.size() - kMax));
}

std::vector<Log::Entry> Log::snapshot() {
    std::lock_guard<std::mutex> lk(mtx_);
    return entries_;
}

void Log::clear() {
    std::lock_guard<std::mutex> lk(mtx_);
    entries_.clear();
}

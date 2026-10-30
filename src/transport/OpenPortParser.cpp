#include "transport/OpenPortParser.h"
#include <algorithm>

void OpenPortParser::feed(const uint8_t* data, int n) {
    if (n <= 0) return;
    buf_.insert(buf_.end(), data, data + n);
}

void OpenPortParser::consume(int n) {
    int m = std::min<int>(n, (int)buf_.size());
    buf_.erase(buf_.begin(), buf_.begin() + m);
}

void OpenPortParser::skip(int n) {
    int m = std::min<int>(n, (int)buf_.size());
    if (onSkipped_ && m > 0)
        onSkipped_(std::vector<uint8_t>(buf_.begin(), buf_.begin() + m));
    consume(n);
}

// Drop everything before the next 'a' that is (or may be) followed by 'r'.
void OpenPortParser::syncToAr() {
    size_t i = 0;
    while (i < buf_.size()) {
        if (buf_[i] == 'a' && (i + 1 >= buf_.size() || buf_[i + 1] == 'r')) break;
        ++i;
    }
    if (i > 0) {
        if (onSkipped_) onSkipped_(std::vector<uint8_t>(buf_.begin(), buf_.begin() + i));
        consume((int)i);
    }
}

OpenPortParser::Item OpenPortParser::poll() {
    while (!buf_.empty()) {
        syncToAr();
        if (buf_.size() < 3) return {};
        int code = buf_[2];
        bool isPacket = (code >= 51 && code < 55); // '3'..'6'
        if (!isPacket) {
            int lim = std::min<int>((int)buf_.size(), 200);
            int nl = -1;
            for (int i = 2; i < lim; ++i) if (buf_[i] == '\n') { nl = i; break; }
            if (nl < 0) {
                if (buf_.size() < 200) return {};
                skip(2);
                continue;
            }
            std::string line(buf_.begin(), buf_.begin() + nl);
            // trimEnd '\r' and ' '
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            consume(nl + 1);
            Item it; it.kind = Item::Kind::Text; it.line = std::move(line);
            return it;
        } else {
            if (buf_.size() < 4) return {};
            int plen = buf_[3];
            if (plen >= 1) {
                int total = plen + 4;
                if ((int)buf_.size() < total) return {};
                int type = buf_[4];
                Item it;
                it.kind    = Item::Kind::Packet;
                it.channel = code - 48;
                it.type    = type;
                it.payload.assign(buf_.begin() + 5, buf_.begin() + total);
                consume(total);
                return it;
            }
            skip(2);
        }
    }
    return {};
}

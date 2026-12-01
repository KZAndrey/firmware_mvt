#pragma once
#include <vector>
static constexpr const char *channelFileName = "channels.proto";
class SafeFile {
    std::vector<uint8_t> pending;
public:
    SafeFile(const char *, bool) {}
    static std::vector<uint8_t> &saved() {
        static std::vector<uint8_t> bytes;
        return bytes;
    }
    size_t write(const uint8_t *data, size_t size) {
        pending.insert(pending.end(), data, data + size);
        return size;
    }
    bool close() { saved().swap(pending); return true; }
};

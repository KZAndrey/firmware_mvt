#pragma once
#include <atomic>
#include <cstdint>

// No payload, SSID, peer address or credentials. WiFi status is the last sample
// made by the gateway loop, not a driver query from inside the transmit hook.
struct MvtTxFault {
    uint32_t at, sequence;
    int result;
    uint32_t wifiSample;
};
class MvtTxFaults {
    static constexpr unsigned slots = 8;
    MvtTxFault items[slots]{};
    unsigned head = 0, count = 0;
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    std::atomic<unsigned> lost{0};
    std::atomic<uint32_t> wifi{0xff};
public:
    void status(uint32_t now, unsigned value) {
        wifi.store((now << 8) | (value & 255u), std::memory_order_relaxed);
    }
    static uint32_t age(const MvtTxFault &f) {
        return (f.at - (f.wifiSample >> 8)) & 0xffffffu;
    }
    void push(uint32_t now, unsigned sequence, int result) {
        if (busy.test_and_set(std::memory_order_acquire)) { ++lost; return; }
        if (count == slots) ++lost;
        else {
            items[(head + count) % slots] = {now, sequence, result, wifi.load(std::memory_order_relaxed)};
            ++count;
        }
        busy.clear(std::memory_order_release);
    }
    bool pop(MvtTxFault &out) {
        if (busy.test_and_set(std::memory_order_acquire)) return false;
        const bool found = count != 0;
        if (found) { out = items[head]; head = (head + 1) % slots; --count; }
        busy.clear(std::memory_order_release);
        return found;
    }
    unsigned drops() const { return lost.load(std::memory_order_relaxed); }
};
extern MvtTxFaults mvtTxFaults;

// Each peak has a single writer. Readers never clear a peak mid-session.
struct MvtWssPeak {
    std::atomic<unsigned> count{0}, bytes{0};
    void observe(unsigned n, unsigned size) {
        if (n > count.load(std::memory_order_relaxed)) count.store(n, std::memory_order_relaxed);
        if (size > bytes.load(std::memory_order_relaxed)) bytes.store(size, std::memory_order_relaxed);
    }
};
struct MvtSampleClock {
    uint32_t last = 0, authAt = 0;
    bool pending = false;
    void authenticated(uint32_t now) { pending = true; authAt = last = now; }
    void stopped() { pending = false; }
    const char *due(uint32_t now) {
        if (pending && uint32_t(now - authAt) >= 60000) {
            pending = false; last = now; return "settled";
        }
        if (uint32_t(now - last) < 30000) return nullptr;
        last = now; return "periodic";
    }
};

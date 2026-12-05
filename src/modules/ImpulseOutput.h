#pragma once
#include <stdint.h>

namespace impulse {
enum class Action : uint8_t { Probe = 1, Pulse, On, Off, Status };
enum class Phase : uint8_t { Ready = 1, Started, Done, Held, Stopped, Rejected, Unknown };

// Independent state for one configured pin. The challenge is single-use, sender-bound and expires on
// the node's monotonic clock. Successful duplicates only read the cached result.
class Output {
  public:
    static constexpr uint32_t maxSeconds = 43200;
    uint32_t ticket = 0, actor = 0, request = 0;
    Phase phase = Phase::Ready;
    bool active() const { return phase == Phase::Started || phase == Phase::Held; }

    Phase status(uint32_t sender, uint32_t token, uint32_t id) const {
        return token && sender == actor && token == ticket && id == request ? phase : Phase::Unknown;
    }
    uint32_t remainingMs(uint32_t now) const {
        const uint32_t elapsed = now - startedAt;
        return phase == Phase::Started && elapsed < durationMs ? durationMs - elapsed : 0;
    }

    void offer(uint32_t sender, uint32_t token, uint32_t now) {
        offeredTo = sender;
        challenge = token;
        offeredAt = now;
    }
    bool expire(uint32_t now) {
        if (phase != Phase::Started || uint32_t(now - startedAt) < durationMs) return false;
        phase = Phase::Done;
        return true;
    }
    Phase apply(uint32_t sender, uint32_t token, uint32_t id, Action op, uint32_t seconds, uint32_t now, bool &changed) {
        changed = false;
        if (!id || !token || !sender) return Phase::Rejected;
        if (token == ticket && id == request && sender == actor)
            return op == previous && seconds == durationMs / 1000 ? phase : Phase::Rejected;
        if (sender != offeredTo || token != challenge || uint32_t(now - offeredAt) >= 60000)
            return Phase::Rejected;
        if (op == Action::Pulse ? (!seconds || seconds > maxSeconds || phase == Phase::Started)
                                : ((op != Action::On && op != Action::Off) || seconds))
            return Phase::Rejected;
        actor = sender;
        ticket = token;
        request = id;
        challenge = 0;
        previous = op;
        startedAt = now;
        durationMs = seconds * 1000;
        phase = op == Action::Pulse ? Phase::Started : op == Action::On ? Phase::Held : Phase::Stopped;
        changed = true;
        return phase;
    }
  private:
    uint32_t offeredTo = 0, challenge = 0, offeredAt = 0, startedAt = 0, durationMs = 0;
    Action previous = Action::Probe;
};
}

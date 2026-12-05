#include "../src/modules/ImpulseOutput.h"
#include <cassert>
#include <initializer_list>
using namespace impulse;
int main() {
    for (uint32_t start : {0u, 0xfffffff0u}) {
        for (uint32_t seconds : {1u, 30u, 43200u}) {
            Output out;
            bool changed=true;
            const auto pulse=[&](uint32_t time){return out.apply(20,90,7,Action::Pulse,seconds,time,changed);};
            assert(pulse(start)==Phase::Rejected && !changed && !out.active());
            out.offer(20,90,start);
            assert(pulse(start)==Phase::Started && changed && out.active());
            assert(pulse(start+900)==Phase::Started && !changed);
            assert(out.status(20,90,7)==Phase::Started);
            assert(out.status(20,91,7)==Phase::Unknown && out.status(21,90,7)==Phase::Unknown);
            assert(out.status(20,90,6)==Phase::Unknown);
            assert(out.remainingMs(start+900)==seconds*1000-900);
            assert(!out.expire(start+seconds*1000-1));
            assert(out.expire(start+seconds*1000));
            assert(out.status(20,90,7)==Phase::Done && out.remainingMs(start+seconds*1000)==0);
            assert(!out.active() && !out.expire(start+seconds*1000));
            assert(pulse(start+seconds*1000)==Phase::Done && !changed);
            out.offer(20,91,start);
            assert(out.apply(20,91,8,Action::On,0,start,changed)==Phase::Held && changed);
            assert(!out.expire(start+86400000));
            assert(pulse(start)==Phase::Rejected && !changed);
        }
    }
    Output out;
    bool changed;
    out.offer(10,20,0);
    assert(out.apply(10,20,1,Action::Pulse,0,1,changed)==Phase::Rejected);
    assert(out.apply(10,20,1,Action::Pulse,43201,1,changed)==Phase::Rejected);
    assert(out.apply(10,20,1,Action::On,1,1,changed)==Phase::Rejected);
    assert(out.apply(11,20,1,Action::On,0,1,changed)==Phase::Rejected);
    assert(out.apply(10,20,1,Action::On,0,60000,changed)==Phase::Rejected);
    out.offer(10,22,60000);
    assert(out.apply(10,22,1,Action::Pulse,1,60001,changed)==Phase::Started);
    out.offer(10,23,60002);
    assert(out.apply(10,23,2,Action::Pulse,1,60003,changed)==Phase::Rejected);
    assert(out.apply(10,23,2,Action::Off,0,60004,changed)==Phase::Stopped && changed);
    assert(!out.expire(61001));
    assert(out.apply(10,22,1,Action::Pulse,1,61002,changed)==Phase::Rejected);
    out.offer(10,24,61005);
    assert(out.apply(10,24,3,Action::Pulse,1,61006,changed)==Phase::Started);
    out.offer(10,25,61007);
    assert(out.apply(10,25,4,Action::On,0,61008,changed)==Phase::Held);
    assert(!out.expire(63000) && out.active());
    // Both GPIOs receive the same request ID, each with its own handshake.
    Output blue, red;
    blue.offer(10, 40, 0);
    red.offer(10, 41, 0);
    assert(red.apply(10, 40, 7, Action::Pulse, 2, 0, changed) == Phase::Rejected);
    assert(blue.apply(10, 40, 7, Action::Pulse, 8, 0, changed) == Phase::Started);
    assert(red.apply(10, 41, 7, Action::Pulse, 2, 0, changed) == Phase::Started);
    assert(red.apply(10, 41, 7, Action::Pulse, 2, 1500, changed) == Phase::Started && !changed);
    assert(red.expire(2000) && !blue.expire(2000) && blue.remainingMs(2000) == 6000);
    red.offer(10, 42, 2100);
    assert(red.apply(10, 42, 8, Action::On, 0, 2100, changed) == Phase::Held);
    blue.offer(10, 43, 2200);
    assert(blue.apply(10, 43, 9, Action::Off, 0, 2200, changed) == Phase::Stopped);
    assert(red.active() && !blue.active());
}

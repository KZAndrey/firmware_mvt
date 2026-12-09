#include <cassert>
#include <cstdio>
#include <thread>
#include <atomic>
#include "../../src/platform/esp32/MvtNetworkObserver.h"
#include "../../src/platform/esp32/MvtTlsBufferPool.h"

int main() {
    MvtTxFaults faults;
    static_assert(sizeof(faults) <= 160, "bounded TX history");
    MvtTxFault f{};
    assert(!faults.pop(f));
    faults.status(0xfffffff0u,3);
    for (unsigned i=0;i<10;++i) faults.push(10+i,i+1,-int(i));
    assert(faults.drops()==2);
    for (unsigned i=0;i<8;++i) {
        assert(faults.pop(f) && f.sequence==i+1 && f.result==-int(i));
        assert(MvtTxFaults::age(f)==26+i && (f.wifiSample&255u)==3);
    }
    assert(!faults.pop(f));
    faults.status(100u,6); faults.push(110,11,12294);
    assert(faults.pop(f) && f.result==12294 && (f.wifiSample&255u)==6 && MvtTxFaults::age(f)==10);
    std::atomic<unsigned> done{0};
    auto produce = [&]() {
        for (unsigned i=1;i<=20000;++i) faults.push(i+50,i,-int(i));
        ++done;
    };
    std::thread a(produce), b(produce);
    unsigned consumed=0;
    while (done.load()!=2) if (faults.pop(f)) {
        assert(f.at==f.sequence+50 && f.result==-int(f.sequence)); ++consumed;
    }
    a.join(); b.join();
    while (faults.pop(f)) ++consumed;
    assert(consumed + faults.drops()==40002);
    MvtWssPeak peak;
    peak.observe(2,800); peak.observe(3,200); peak.observe(1,900);
    assert(peak.count==3 && peak.bytes==900);
    MvtSampleClock clock;
    const uint32_t start=0xffffbb00u;
    clock.authenticated(start);
    assert(!clock.due(start+29999));
    assert(std::strcmp(clock.due(start+30000),"periodic")==0);
    assert(std::strcmp(clock.due(start+60000),"settled")==0 && !clock.due(start+60001));
    clock.authenticated(10); clock.stopped();
    assert(std::strcmp(clock.due(60010),"periodic")==0);
    MvtTlsBufferPool<80> pool;
    assert(!pool.occupied() && !pool.allocate(12));
    auto p=pool.allocate(80), q=pool.allocate(80);
    assert(p && q && pool.occupied()==2 && !pool.allocate(80));
    assert(pool.release(p) && pool.occupied()==1 && pool.release(q) && !pool.occupied());
    puts("PASS bounded network observer: concurrent faults, overflow accounting, wrap, retirement, peaks, TLS ownership");
}

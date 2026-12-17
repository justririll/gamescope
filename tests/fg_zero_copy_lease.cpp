#include "../src/Utils/FgMfv3DirectLease.hpp"
#include <cassert>
int main()
{
    using Lease=gamescope::fg::MfDirectLease;
    using P=Lease::Phase;
    Lease l;
    auto first=l.reserve(1,10);
    assert(first && first->prime && first->slot==1);
    assert(!l.reserve(2,11) && !l.packReady(9) && l.packReady(10));
    assert(!l.sent(first->cookie+1) && l.sent(first->cookie));
    assert(!l.dspDone(first->cookie,true) && l.phase()==P::OutputReady);
    assert(!l.warp(first->cookie,11) && l.releasable(first->cookie,10));
    auto second=l.reserve(2,11);
    assert(second && !second->prime && second->slot==0);
    assert(l.packReady(11) && l.sent(second->cookie));
    assert(!l.dspDone(first->cookie,true) && l.dspDone(second->cookie,true));
    assert(l.warp(second->cookie,12) && !l.releasable(second->cookie,11));
    assert(!l.reserve(3,13));
    l.resetHistory();
    assert(l.releasable(second->cookie,12));
    auto third=l.reserve(3,13);
    assert(third && third->prime && l.packReady(13) && l.sent(third->cookie));
    assert(!l.dspDone(third->cookie,false) && l.phase()==P::Unusable);
    assert(!l.reserve(4,14) && !l.releasable(third->cookie,14));
    Lease afterGap;
    auto abandoned=afterGap.reserve(9,8);
    assert(abandoned);
    afterGap.resetHistory();
    assert(!afterGap.packReady(7) && !afterGap.packReady(8) && afterGap.phase()==P::Idle);
    assert(afterGap.reserve(10,9)->prime);

    // A worker wake can report fatal while a submitted warp still owns the
    // output. Quarantine must not turn its pending timeline into a release.
    Lease fault;
    auto seed=fault.reserve(1,20);
    assert(seed && fault.packReady(20) && fault.sent(seed->cookie));
    assert(!fault.dspDone(seed->cookie,true) && fault.releasable(seed->cookie,20));
    auto pair=fault.reserve(2,21);
    assert(pair && fault.packReady(21) && fault.sent(pair->cookie));
    assert(fault.dspDone(pair->cookie,true) && fault.warp(pair->cookie,22));
    fault.quarantine();
    fault.resetHistory();
    assert(fault.phase()==P::Unusable && !fault.releasable(pair->cookie,21));
    assert(!fault.releasable(pair->cookie,22) && !fault.reserve(3,23));
}

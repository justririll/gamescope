#include "../src/Utils/FgDeadline.hpp"
#include <cassert>

using namespace gamescope::fg;

int main()
{
    Deadline d;
    constexpr Stamp tick = 8333333;
    auto run = [&](Stamp slot, std::optional<Original> o,
        std::optional<Generated> g, Stamp newest, Stamp lateness=0)
    {
        return d.decide(slot, slot*tick+lateness, slot*tick, o, g, newest);
    };

    // 60→120 on consecutive display slots.
    assert(run(0,Original{10,0,0},{},10)==Decision::Original);
    assert(run(1,{},Generated{10,11,tick-1,1},11)==Decision::Generated);
    assert(run(1,Original{11,0,1},{},11)==Decision::None);
    assert(run(2,Original{11,tick,2},{},11)==Decision::Original);

    // Missing / late frames do not block originals or reappear later.
    assert(run(3,{},Generated{11,12,3*tick+1,3},12)==Decision::None);
    assert(run(3,{},Generated{11,12,3*tick+1,3},12,1)==Decision::None);
    assert(run(4,Original{12,3*tick,4},Generated{11,12,3*tick+1,3},12,1)==Decision::Original);
    assert(run(5,{},Generated{11,12,3*tick+1,3},12)==Decision::None);

    // Fresh original at overlapping deadline wins, including over a previous generation.
    assert(run(6,Original{13,6*tick,6},Generated{12,13,6*tick-1,6},13)==Decision::Original);
    assert(run(7,{},Generated{13,14,7*tick-1,7},15)==Decision::None);
    assert(run(8,{},Generated{13,15,8*tick-1,8},15)==Decision::None);
    assert(run(9,Original{15,9*tick,9},{},15)==Decision::Original);
    assert(run(8,Original{16,8*tick,8},{},16)==Decision::None);

    // 45fps/VRR: input age may differ, but slots and no-repeat rule remain.
    assert(run(11,{},Generated{15,16,11*tick-1,11},16)==Decision::Generated);
    assert(run(12,{},Generated{15,16,11*tick-1,12},16)==Decision::None);
    assert(run(13,Original{16,12*tick,13},{},16)==Decision::Original);
}

#include "gpu/backend/simulation_clock.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {
using libnoisemaker::backend::SimulationClock;

void check(bool ok, const char* reason) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", reason);
        std::exit(1);
    }
}

void test_cadence() {
    for (int fps : {24, 30, 60, 120}) {
        SimulationClock clock;
        int64_t next = 0;
        for (int frame = 0; frame <= fps * 10; ++frame) {
            const double time = frame == fps * 10 ? 0 : frame / (fps * 10.0);
            const auto result = clock.advance(time, false);
            check(result.start == (frame == 0) && !result.discontinuity, "continuous playback across the wrap");
            for (auto step : result.steps) check(step == next++, "no skipped or duplicate steps");
            check(next == 1 + frame * 60 / fps, "the target grid step is independent of display cadence");
        }
        check(clock.stepsSinceStart() == 601 && clock.stepTime(600) == 0, "the wrap lands on the grid");
    }
}

void test_transport() {
    SimulationClock clock;
    clock.seek(0.1);
    check(clock.advance(0.25).start, "a seek before the first frame leaves a start pending");
    check(clock.advance(0.25 - 1e-10).steps.empty(), "sub-epsilon jitter does not wrap");
    clock.markEdit();
    const auto edit = clock.advance(0.25);
    check(edit.edit && edit.steps == std::vector<int64_t>{151}, "a paused edit steps once");
    check(clock.advance(0.25).steps.empty(), "the edit is consumed");
    check(clock.advance(151.0 / 600).steps == edit.steps, "an edit leaves the playback position intact");
    clock.markEdit();
    check(clock.advance(151.0 / 600, false).steps.empty(), "a playing edit adds no step");
    clock.seek(0.5);
    check(clock.advance(0.5).steps.empty(), "a seek keeps the state");
    check(clock.advance(0.55).steps.size() == 30, "catch up at the limit");
    const auto jump = clock.advance(0.75);
    check(jump.discontinuity && !jump.start && jump.deltaTime == 0 && clock.stepsSinceStart() == 1 &&
          jump.steps == std::vector<int64_t>{450}, "a large jump re-anchors");
    clock.setLoopDuration(0.1);
    check(clock.advance(0.0).seek && clock.advance(0.5).steps.size() == 3, "short loop uses a half-loop limit");
    clock.setLoopDuration(0.101);
    check(clock.advance(0.8).seek, "a duration change seeks even with the same grid");
    clock.reset();
    check(clock.advance(5.0 / 6).start, "reset starts at the render time");
    const auto wrap = clock.advance(0);
    check(wrap.steps == std::vector<int64_t>{6} && std::abs(wrap.deltaTime - 1.0 / 6) < 1e-15,
          "wrapped render delta includes the end of the loop");
}

void test_bounds() {
    const auto inf = std::numeric_limits<double>::infinity();
    SimulationClock clock;
    check(clock.nextStepTime(-1.0 / 600) == 0 && clock.nextStepTime(1) == 1.0 / 600, "step time wraps");
    for (double time : {inf, -inf, std::nan(""), 1e30}) {
        clock.seek(time);
        check(clock.advance(time).steps.empty(), "unsafe times are ignored");
    }
    check(clock.advance(0).start && clock.nextStepTime(inf) == 1.0 / 600, "unsafe times leave the clock usable");
    clock.setLoopDuration(inf);
    check(clock.stepSize() == 1, "invalid duration uses a single step");
    clock.setLoopDuration(1e308);
    check(clock.stepSize() == 1.0 / 2251799813685247.0, "an overflowing duration preserves safe grid arithmetic");
}
}  // namespace

int main() {
    test_cadence();
    test_transport();
    test_bounds();
    return 0;
}

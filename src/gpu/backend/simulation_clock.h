#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace libnoisemaker::backend {

// Mirrors runtime/simulation-clock.js. Track the integer grid across loop wraps
// and derive step time from the grid, never by accumulating a frame delta.
class SimulationClock {
public:
    struct Result {
        std::vector<int64_t> steps;
        bool start = false;
        bool discontinuity = false;
        bool seek = false;
        bool edit = false;
        double deltaTime = 0;
    };

    void setLoopDuration(double seconds) {
        if (anchored_) seekPending_ = true;
        constexpr int64_t maxSteps = (maxSafe - 2) / 4;
        const double count = std::isfinite(seconds) && seconds > 0 ? std::round(60 * seconds) : 1;
        perLoop_ = static_cast<int64_t>(std::clamp(count, 1.0, static_cast<double>(maxSteps)));
    }

    double stepSize() const { return 1.0 / perLoop_; }
    int64_t stepsSinceStart() const { return stepsSinceStart_; }
    double stepTime(int64_t index) const {
        return static_cast<double>((index % perLoop_ + perLoop_) % perLoop_) / perLoop_;
    }
    double nextStepTime(double time) const {
        const auto step = gridStep(time);
        return stepTime(step ? *step + 1 : (anchored_ ? lastStep_ + 1 : 0));
    }

    void reset() {
        anchored_ = seekPending_ = editPending_ = false;
        lastTime_ = 0;
        lastStep_ = loops_ = stepsSinceStart_ = 0;
    }
    void markEdit() { editPending_ = true; }
    void clearEdit() { editPending_ = false; }
    void seek(double time) {
        if (const auto step = gridStep(time); anchored_ && step) {
            seekPending_ = false;
            loops_ = 0;
            lastTime_ = time;
            lastStep_ = *step;
        }
    }

    Result advance(double time, bool stopped = true) {
        Result result;
        const auto step = gridStep(time);
        if (!step) return result;
        const bool edit = editPending_;
        editPending_ = false;
        if (!anchored_) {
            result.start = true;
            anchor(time, *step, result);
            return result;
        }
        if (seekPending_) {
            seek(time);
            result.seek = true;
            return result;
        }
        const bool same = time <= lastTime_ && lastTime_ - time <= epsilon / perLoop_;
        const bool wrap = !same && time < lastTime_;
        const int64_t loops = loops_ + (wrap ? 1 : 0);
        const int64_t target = same ? lastStep_ : loops * perLoop_ + *step;
        const int64_t due = target - lastStep_;
        const double delta = same ? 0 : (wrap ? 1.0 : 0.0) + (time - lastTime_);
        const int64_t limit = std::min<int64_t>(30, (perLoop_ + 1) / 2);
        if (target >= maxSafe || due < 0 || due > limit || delta < 0) {
            result.discontinuity = true;
            anchor(time, *step, result);
            return result;
        }

        if (!same) {
            loops_ = loops;
            lastTime_ = time;
        }
        result.deltaTime = delta;
        for (int64_t g = lastStep_ + 1; g <= target; ++g) result.steps.push_back(g);
        lastStep_ = target;
        if (due == 0 && edit && stopped) {
            // Preview the next step without moving ahead of the playhead.
            result.steps.push_back(lastStep_ + 1);
            result.edit = true;
        }
        stepsSinceStart_ += static_cast<int64_t>(result.steps.size());
        return result;
    }

private:
    static constexpr double epsilon = 1e-6;
    static constexpr int64_t maxSafe = 9007199254740991LL;
    int64_t perLoop_ = 600;
    bool anchored_ = false;
    bool seekPending_ = false;
    bool editPending_ = false;
    double lastTime_ = 0;
    int64_t lastStep_ = 0;
    int64_t loops_ = 0;
    int64_t stepsSinceStart_ = 0;

    std::optional<int64_t> gridStep(double time) const {
        const double step = std::floor(time * perLoop_ + epsilon);
        if (!std::isfinite(step) || std::abs(step) >= maxSafe) return std::nullopt;
        return static_cast<int64_t>(step);
    }
    void anchor(double time, int64_t step, Result& result) {
        anchored_ = true;
        seekPending_ = false;
        loops_ = 0;
        lastTime_ = time;
        lastStep_ = step;
        stepsSinceStart_ = 1;
        result.steps.push_back(step);
    }
};

}  // namespace libnoisemaker::backend

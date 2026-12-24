#pragma once
// When to build a value that a panel reads over and over: shortly before the next read, so what the
// read takes is new, instead of right after the last one, where it would age until then.
#include <algorithm>
#include <chrono>

namespace rtx::reader {

class ReadPace {
public:
    using Clock = std::chrono::steady_clock;
    using Ms    = std::chrono::milliseconds;

    void Read(Clock::time_point now) {
        // Several readers in one refresh are one read.
        if (read_ && now - last_ < Ms(10)) return;
        period_ = read_ ? now - last_ : Clock::duration::zero();
        last_ = now;
        read_ = true;
        taken_ = true;
    }
    // `cost` is how long the build took. A value nobody has taken since is never due.
    void Built(Clock::time_point now, Clock::duration cost) { taken_ = false; cost_ = cost; built_ = now; }
    bool Due(Clock::time_point now) const {
        return taken_ && now >= built_ + kFloor && now >= last_ + std::clamp<Clock::duration>(period_ - cost_ - kLead, Clock::duration::zero(), kLongest);
    }

private:
    // Room for a read that comes early and for the loop's own step. A read further off than kLongest is
    // not waited for: its reader may have changed pace.
    static constexpr Ms kLead{70};
    static constexpr Ms kLongest{1000};
    // Many readers out of step with each other still cost no more than ten builds a second.
    static constexpr Ms kFloor{100};

    Clock::time_point last_{};
    Clock::time_point built_{};
    Clock::duration   period_{};
    Clock::duration   cost_{};
    bool              read_  = false;
    bool              taken_ = false;
};

}  // namespace rtx::reader

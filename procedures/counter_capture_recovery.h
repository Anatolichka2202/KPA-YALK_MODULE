#pragma once

#include <string_view>

namespace miltech::brp {

// Один повтор на сеанс. Решение о повторе ещё не разрешает открывать
// COM: сначала должен подтвердиться останов прежнего тракта.
class CounterCaptureRecovery {
public:
    bool schedule(std::string_view error, bool standAllowsRetry, bool captureBusy,
                  bool counterConfirmed)
    {
        if (state_ != State::Available || !standAllowsRetry || captureBusy || counterConfirmed)
            return false;
        const bool overrun = error == "E2010: ADC buffer overrun"
            || error.compare(0, sizeof("E2010: ADC buffer overrun; ") - 1,
                             "E2010: ADC buffer overrun; ") == 0;
        if (!overrun && error != "E2010: data wait timeout"
            && error != "E2010: incomplete or invalid ADC read")
            return false;
        state_ = State::Pending;
        return true;
    }

    bool pending() const { return state_ == State::Pending; }
    void cancel() { state_ = State::Used; }

    bool completeStop(bool stopConfirmed)
    {
        if (!pending()) return false;
        cancel();
        return stopConfirmed;
    }

private:
    enum class State { Available, Pending, Used };
    State state_ = State::Available;
};

} // namespace miltech::brp

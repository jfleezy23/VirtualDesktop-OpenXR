#pragma once

#include "auto_nr_startup_boost.h"

#include <atomic>
#include <chrono>
#include <optional>

namespace virtualdesktop_openxr {
    // One request per submission worker. The driver can spend longer than a
    // display period waking up. Neither driver call belongs on a frame thread.
    class AutoFgTransitionBoost {
        using Clock = std::chrono::steady_clock;
        struct State {
            Microsoft::WRL::ComPtr<ID3D11Device> submission;
            Clock::time_point deadline{};
            std::atomic<bool> stopping{false};
            std::optional<AutoNrStartupBoost> boost;
            wil::unique_threadpool_timer timer;
        };

        static void CALLBACK release(PTP_CALLBACK_INSTANCE, void* opaque, PTP_TIMER) noexcept {
            static_cast<State*>(opaque)->boost.reset();
        }

        static void CALLBACK enable(PTP_CALLBACK_INSTANCE, void* opaque, PTP_WORK) noexcept {
            auto& state = *static_cast<State*>(opaque);
            const auto current = [&state] { return !state.stopping.load() && Clock::now() < state.deadline; };
            if (!current())
                return;
            state.boost.emplace().start(state.submission.Get(), true, current);
            const auto remaining = state.deadline - Clock::now();
            if (!state.boost->active() || state.stopping.load() || remaining <= Clock::duration::zero()) {
                state.boost.reset();
                return;
            }
            // Only release touches the boost after the timer is armed. No
            // dependence on further SDK callbacks or game submissions.
            const auto ticks = std::chrono::ceil<std::chrono::duration<int64_t, std::ratio<1, 10000000>>>(remaining);
            ULARGE_INTEGER due{};
            due.QuadPart = static_cast<ULONGLONG>(-ticks.count());
            FILETIME ft{due.LowPart, due.HighPart};
            SetThreadpoolTimer(state.timer.get(), &ft, 0, 0);
        }

      public:
        AutoFgTransitionBoost() = default;
        AutoFgTransitionBoost(const AutoFgTransitionBoost&) = delete;
        AutoFgTransitionBoost& operator=(const AutoFgTransitionBoost&) = delete;
        void start(ID3D11Device* submission) noexcept {
            if (attempted_ || !submission)
                return;
            attempted_ = true;
            state_.deadline = Clock::now() + std::chrono::milliseconds(150);
            state_.submission = submission;
            state_.timer.reset(CreateThreadpoolTimer(release, &state_, nullptr));
            if (!state_.timer)
                return;
            work_.reset(CreateThreadpoolWork(enable, &state_, nullptr));
            if (work_)
                SubmitThreadpoolWork(work_.get());
        }

        ~AutoFgTransitionBoost() noexcept {
            // Stop the only possible timer producer before cancelling and
            // draining the timer. Both drains are confined to worker exit.
            state_.stopping = true;
            work_.reset();
            state_.timer.reset();
        }

      private:
        bool attempted_{};
        State state_;
        wil::unique_threadpool_work work_;
    };
} // namespace virtualdesktop_openxr

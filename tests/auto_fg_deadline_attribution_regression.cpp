#include "../virtualdesktop-openxr/auto_fg_deadline_attribution.h"

#include <iostream>
#include <limits>

using virtualdesktop_openxr::AutoFgDeadlineStage;
using virtualdesktop_openxr::AutoFgDeadlineState;
using virtualdesktop_openxr::AutoFgDeadlineWitness;
using virtualdesktop_openxr::classifyAutoFgDeadline;

namespace {
    using State = AutoFgDeadlineState;
    using Stage = AutoFgDeadlineStage;

    constexpr double target = 10.0;
    unsigned checks{};
    unsigned failures{};

    void check(bool passed, const char* label) {
        ++checks;
        if (!passed) {
            ++failures;
            std::cerr << "FAIL " << label << '\n';
        }
    }
} // namespace

int main() {
    const AutoFgDeadlineWitness missing;
    check(missing.at(target) == State::unknown, "no observation means unknown");

    AutoFgDeadlineWitness ready;
    ready.observe(8.0, 9.0, true);
    check(ready.at(target) == State::ready, "complete read before cutoff proves readiness");
    check(ready.at(9.0) == State::unknown, "completion bracket touching cutoff is ambiguous");

    AutoFgDeadlineWitness pending;
    pending.observe(9.0, 9.5, false);
    check(pending.at(target) == State::unknown, "an early pending read does not prove lateness");
    pending.observe(10.0, 10.1, false);
    pending.observe(10.2, 10.3, true);
    check(pending.at(target) == State::pending, "pending at cutoff remains proven after completion");
    check(pending.at(11.0) == State::ready, "the same stage may be ready for a later slot");

    AutoFgDeadlineWitness straddle;
    straddle.observe(9.9, 10.1, true);
    check(straddle.at(target) == State::unknown, "complete read straddling cutoff is ambiguous");
    AutoFgDeadlineWitness straddlePending;
    straddlePending.observe(9.9, 10.1, false);
    check(straddlePending.at(target) == State::unknown, "pending read straddling cutoff is ambiguous");

    AutoFgDeadlineWitness backwards;
    backwards.observe(9.0, 8.0, true);
    backwards.observe(8.0, 9.0, true);
    check(backwards.at(target) == State::unknown, "backwards clock invalidates later evidence");
    AutoFgDeadlineWitness overlap;
    overlap.observe(8.0, 9.0, false);
    overlap.observe(8.5, 9.5, true);
    check(overlap.at(target) == State::unknown, "overlapping observations are not ordered");
    AutoFgDeadlineWitness regression = ready;
    regression.observe(10.0, 10.1, false);
    check(regression.at(target) == State::unknown, "an already complete fence cannot regress");
    AutoFgDeadlineWitness removed = pending;
    removed.invalidate();
    removed.observe(10.4, 10.5, true);
    check(removed.at(target) == State::unknown, "device removal erases and forbids fence evidence");

    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double infinity = std::numeric_limits<double>::infinity();
    AutoFgDeadlineWitness corrupt;
    corrupt.observe(nan, infinity, true);
    check(corrupt.at(target) == State::unknown, "nonfinite observation is unknown");
    for (double invalidTarget : {0., -1., nan, infinity}) {
        check(ready.at(invalidTarget) == State::unknown &&
                  classifyAutoFgDeadline(invalidTarget, ready, ready, ready, ready, ready, 8.0, 9.0, true) ==
                      Stage::unknown,
              "invalid deadline never attributes");
    }

    const auto classifies = [](const AutoFgDeadlineWitness& source,
                               const AutoFgDeadlineWitness& flowInput,
                               const AutoFgDeadlineWitness& flow,
                               const AutoFgDeadlineWitness& synth,
                               const AutoFgDeadlineWitness& copy,
                               Stage expected,
                               const char* label,
                               double endEnter = 0.,
                               double endReturn = 0.,
                               bool expectedEndSucceeded = false) {
        check(classifyAutoFgDeadline(
                  target, source, flowInput, flow, synth, copy, endEnter, endReturn, expectedEndSucceeded) == expected,
              label);
    };
    classifies(missing,
               missing,
               missing,
               missing,
               missing,
               Stage::onTime,
               "matching native End through cutoff proves on-time",
               9.0,
               10.0,
               true);
    classifies(missing,
               missing,
               missing,
               missing,
               missing,
               Stage::unknown,
               "replayed native End is not proof of on-time content",
               9.0,
               9.5);
    classifies(pending,
               ready,
               pending,
               missing,
               missing,
               Stage::sourcePending,
               "raw flow input may be ready before the final NR source");
    classifies(ready,
               pending,
               pending,
               missing,
               missing,
               Stage::flowInputPending,
               "late packed flow input is not late optical-flow work");
    classifies(ready,
               ready,
               pending,
               missing,
               missing,
               Stage::flowPending,
               "a confirmed late flow fence has both inputs ready");
    classifies(missing,
               ready,
               pending,
               missing,
               missing,
               Stage::unknown,
               "a pending early flow cannot blame flow when final NR readiness is unknown");
    classifies(ready,
               missing,
               pending,
               missing,
               missing,
               Stage::unknown,
               "missing flow-feed observation cannot blame optical flow");
    classifies(ready,
               ready,
               ready,
               pending,
               missing,
               Stage::syntheticPending,
               "source and flow ready while synthesis is still pending");
    classifies(ready,
               ready,
               missing,
               pending,
               missing,
               Stage::unknown,
               "pending synthesis output does not locate an unseen flow boundary");
    classifies(missing,
               missing,
               missing,
               ready,
               pending,
               Stage::deliveryPending,
               "synthetic-ready and proved copy pending identify a skipped slot");
    classifies(missing,
               missing,
               missing,
               ready,
               missing,
               Stage::unknown,
               "dropped slot with no downstream evidence stays unknown");
    classifies(missing,
               missing,
               missing,
               ready,
               ready,
               Stage::nativeEnd,
               "ready exact synthetic copy with End crossing cutoff",
               9.5,
               10.2,
               true);
    classifies(missing,
               missing,
               missing,
               ready,
               missing,
               Stage::unknown,
               "End crossing without copy proof cannot distinguish delivery from SDK service",
               9.5,
               10.2,
               true);
    classifies(missing,
               missing,
               missing,
               missing,
               ready,
               Stage::nativeEnd,
               "an exact ready copy proves synthesis even without a separate output sample",
               9.5,
               10.2,
               true);
    classifies(missing,
               missing,
               missing,
               ready,
               ready,
               Stage::deliveryPending,
               "late End entry cannot blame End service",
               10.1,
               10.2,
               true);
    classifies(missing,
               missing,
               missing,
               ready,
               ready,
               Stage::unknown,
               "mismatched late End cannot blame native call",
               9.5,
               10.2);
    classifies(
        missing, missing, missing, ready, ready, Stage::unknown, "late End clock must be ordered", 10.3, 10.2, true);
    classifies(ready, pending, ready, missing, missing, Stage::unknown, "flow cannot finish before its own input");
    classifies(pending,
               missing,
               missing,
               ready,
               ready,
               Stage::unknown,
               "a synthetic completion cannot precede final source readiness");
    classifies(ready, ready, pending, missing, ready, Stage::unknown, "copy cannot precede optical-flow completion");
    classifies(missing, missing, missing, pending, ready, Stage::unknown, "copy cannot precede the synthesis fence");
    classifies(missing,
               missing,
               missing,
               pending,
               missing,
               Stage::onTime,
               "an exact on-time End is decisive despite absent or stale diagnostic evidence",
               9.0,
               9.5,
               true);

    if (failures)
        return 1;
    std::cout << "PASS " << checks << " Auto FG deadline attribution checks\n";
}

#include "../virtualdesktop-openxr/auto_fg_flow_observation.h"

#include <cstdio>
#include <initializer_list>
#include <cstdlib>

using namespace virtualdesktop_openxr;
namespace {
    unsigned checks{};
    void check(bool ok) {
        ++checks;
        if (!ok) {
            std::fprintf(stderr, "failed at %u\n", checks);
            std::abort();
        }
    }

    struct Fence {
        uint64_t done{};
        unsigned reads{};
        uint64_t GetCompletedValue() noexcept {
            ++reads;
            return done;
        }
    } pack, left, right;

    VDXRFG_DeadlineFencesV2 sample{};
    HRESULT answer = S_OK;
    unsigned v1Calls{}, v2Calls{};
    HRESULT WINAPI ordered(void*, uint64_t token, VDXRFG_DeadlineFencesV1* out) noexcept {
        ++v1Calls;
        check(out->api_version == 1 && out->struct_size == sizeof(*out));
        *out = {sizeof(*out), 1, token, 3, 41, 43, &pack, 5, &right, 17};
        return S_OK;
    }
    HRESULT WINAPI stereo(void*, uint64_t token, VDXRFG_DeadlineFencesV2* out) noexcept {
        ++v2Calls;
        check(token == 11 && out->api_version == 2 && out->struct_size == sizeof(*out));
        *out = sample;
        return answer;
    }
} // namespace

int main() {
    using S = AutoFgDeadlineState;
    VDXRFG_TicketV1 ticket{};
    ticket.token = 11;
    ticket.generation = 3;
    ticket.previous_serial = 41;
    ticket.current_serial = 43;
    const VDXRFG_DeadlineFencesV2 good{sizeof(good), 2, 11, 3, 41, 43, &pack, 5, {&left, &right}, {12, 17}};
    VDXRFG_DeadlineFencesV2 result{};
    sample = good;
    auto query = [&] { return queryAutoFgFlow(&pack, ticket, stereo, ordered, result); };
    check(!query());
    ticket.role_mask = 1;
    ticket.prime = 1;
    check(!query() && !v2Calls && !v1Calls);
    ticket.prime = 0;
    for (auto mask : {1u, 3u, 11u}) {
        ticket.role_mask = mask;
        check(query() && result.pack_ready_fence == &pack && result.pack_ready_value == 5 &&
              result.flow_ready_fence[0] == &left && result.flow_ready_value[0] == 12 &&
              result.flow_ready_fence[1] == &right && result.flow_ready_value[1] == 17);
    }
    check(v2Calls == 3 && !v1Calls && !pack.reads && !left.reads && !right.reads);
    auto bad = [&](auto change) {
        sample = result = good;
        change(sample);
        check(!query() && !result.pack_ready_fence && !result.flow_ready_fence[0] && !result.flow_ready_fence[1]);
    };
    bad([](auto& r) { --r.struct_size; });
    bad([](auto& r) { --r.api_version; });
    bad([](auto& r) { --r.token; });
    bad([](auto& r) { --r.generation; });
    bad([](auto& r) { --r.previous_serial; });
    bad([](auto& r) { --r.current_serial; });
    bad([](auto& r) { r.pack_ready_fence = nullptr; });
    bad([](auto& r) { r.pack_ready_value = UINT64_MAX; });
    bad([](auto& r) { r.pack_ready_value = 0; });
    bad([](auto& r) { r.flow_ready_fence[0] = r.flow_ready_fence[1]; });
    for (unsigned i = 0; i < 2; ++i) {
        bad([i](auto& r) { r.flow_ready_fence[i] = r.pack_ready_fence; });
        bad([i](auto& r) { r.flow_ready_fence[i] = nullptr; });
        bad([i](auto& r) { r.flow_ready_value[i] = UINT64_MAX; });
        bad([i](auto& r) { r.flow_ready_value[i] = 0; });
    }
    sample = good;
    answer = S_FALSE;
    check(!query());
    answer = E_FAIL;
    check(!query() && !v1Calls);
    check(queryAutoFgFlow(&pack, ticket, nullptr, ordered, result) && v1Calls == 1 &&
          result.flow_ready_fence[0] == &right && !result.flow_ready_fence[1]);
    check(!queryAutoFgFlow(&pack, ticket, nullptr, nullptr, result));
    for (uint64_t l : {11ull, 12ull, 13ull, UINT64_MAX}) {
        for (uint64_t r : {16ull, 17ull, 18ull, UINT64_MAX}) {
            left = {l};
            right = {r};
            const auto state = sampleAutoFgPoint(&left, 12, &right, 17);
            check(left.reads == 1 && right.reads == 1);
            check(state == (l == UINT64_MAX || r == UINT64_MAX ? S::unknown
                            : l >= 12 && r >= 17               ? S::ready
                                                               : S::pending));
        }
    }
    left = {12};
    right = {17};
    check(sampleAutoFgPoint(&left, 12) == S::ready && left.reads == 1 && !right.reads);
    check(sampleAutoFgPoint(&left, 13) == S::pending);
    check(sampleAutoFgPoint(&left, 12, &right, 0) == S::unknown);
    AutoFgDeadlineWitness flow;
    left = {11};
    flow.observe(5., 5.1, sampleAutoFgPoint(&left, 12, &right, 17) == S::ready);
    left.done = 12;
    flow.observe(6.9, 7.1, sampleAutoFgPoint(&left, 12, &right, 17) == S::ready);
    check(flow.at(5.) == S::pending && flow.at(6.) == S::unknown && flow.at(7.) == S::unknown &&
          flow.at(7.2) == S::ready);
    flow.invalidate();
    check(flow.at(8.) == S::unknown);
    std::printf("PASS %u checks\n", checks);
}

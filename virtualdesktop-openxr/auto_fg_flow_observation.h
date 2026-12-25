#pragma once

#include "../nr-frame-generation/include/vdxr_fg_api.h"
#include "auto_fg_deadline_attribution.h"

namespace virtualdesktop_openxr {
    // Capture only. Never fall back to an older receipt for a malformed or missing
    // V2 observation. V1 describes the final point of the old ordered eye chain.
    inline bool queryAutoFgFlow(void* context,
                                const VDXRFG_TicketV1& ticket,
                                VDXRFG_GetDeadlineFencesV2Fn stereo,
                                VDXRFG_GetDeadlineFencesV1Fn ordered,
                                VDXRFG_DeadlineFencesV2& result) noexcept {
        result = {};
        if (ticket.prime || !ticket.token || !(ticket.role_mask & 1u))
            return false;
        const auto matches = [&](const auto& receipt, uint32_t version) {
            return receipt.struct_size == sizeof(receipt) && receipt.api_version == version &&
                   receipt.token == ticket.token && receipt.generation == ticket.generation &&
                   receipt.previous_serial == ticket.previous_serial &&
                   receipt.current_serial == ticket.current_serial && receipt.pack_ready_fence &&
                   receipt.pack_ready_value && receipt.pack_ready_value != UINT64_MAX;
        };
        const auto point = [](void* pack, void* fence, uint64_t value) {
            return fence && fence != pack && value && value != UINT64_MAX;
        };
        if (stereo) {
            VDXRFG_DeadlineFencesV2 both{sizeof(both), VDXRFG_API_VERSION_2};
            if (stereo(context, ticket.token, &both) != S_OK || !matches(both, VDXRFG_API_VERSION_2) ||
                !point(both.pack_ready_fence, both.flow_ready_fence[0], both.flow_ready_value[0]) ||
                !point(both.pack_ready_fence, both.flow_ready_fence[1], both.flow_ready_value[1]) ||
                both.flow_ready_fence[0] == both.flow_ready_fence[1])
                return false;
            result = both;
            return true;
        }
        VDXRFG_DeadlineFencesV1 legacy{sizeof(legacy), VDXRFG_API_VERSION};
        if (!ordered || ordered(context, ticket.token, &legacy) != S_OK || !matches(legacy, VDXRFG_API_VERSION) ||
            !point(legacy.pack_ready_fence, legacy.flow_ready_fence, legacy.flow_ready_value))
            return false;
        result.pack_ready_fence = legacy.pack_ready_fence;
        result.pack_ready_value = legacy.pack_ready_value;
        result.flow_ready_fence[0] = legacy.flow_ready_fence;
        result.flow_ready_value[0] = legacy.flow_ready_value;
        return true;
    }

    // Record a single witness per clock bracket. Even a pending first eye must
    // not hide device removal on the other one.
    template <class Fence>
    inline AutoFgDeadlineState
    sampleAutoFgPoint(Fence* first, uint64_t value, Fence* other = nullptr, uint64_t otherValue = 0) noexcept {
        using State = AutoFgDeadlineState;
        if (!first || !value || value == UINT64_MAX || (other != nullptr) != (otherValue != 0) ||
            otherValue == UINT64_MAX)
            return State::unknown;
        const auto a = first->GetCompletedValue();
        const auto b = other ? other->GetCompletedValue() : 0;
        if (a == UINT64_MAX || b == UINT64_MAX)
            return State::unknown;
        return a >= value && b >= otherValue ? State::ready : State::pending;
    }
} // namespace virtualdesktop_openxr

// C ABI for offline replay. The runtime and Python harness run the same governor.
#include "../virtualdesktop-openxr/auto_fg_policy.h"
#include <new>

#ifdef _WIN32
#define REPLAY_EXPORT extern "C" __declspec(dllexport)
#else
#define REPLAY_EXPORT extern "C" __attribute__((visibility("default")))
#endif

using namespace vdxr::auto_fg;

REPLAY_EXPORT Governor* replay_create(int cap) noexcept {
    return new (std::nothrow) Governor(cap);
}
REPLAY_EXPORT Governor* replay_create_seeded(int cap, int initial) noexcept {
    if (cap < 1 || cap > 4 || (initial != 2 && initial != 3) || initial > cap)
        return nullptr;
    return new (std::nothrow) Governor(cap, initial);
}
REPLAY_EXPORT void replay_destroy(Governor* governor) noexcept {
    delete governor;
}
REPLAY_EXPORT const char* replay_observe_evidence(Governor* governor,
                                                  const Window* window,
                                                  bool nativeWitness,
                                                  bool visiblePause,
                                                  int nativeFence,
                                                  int* action,
                                                  int* requested,
                                                  int* stable) noexcept {
    const auto fence = nativeFence >= 0 && nativeFence <= static_cast<int>(NativePrimeFence::DeviceRemoved)
                           ? static_cast<NativePrimeFence>(nativeFence)
                           : NativePrimeFence::Unavailable;
    const Decision result = governor->observe(*window, nativeWitness, visiblePause, [fence] { return fence; });
    *action = static_cast<int>(result.action);
    *requested = result.mode;
    *stable = governor->stableMode();
    return result.reason;
}

REPLAY_EXPORT const char*
replay_observe(Governor* governor, const Window* window, int* action, int* requested, int* stable) noexcept {
    return replay_observe_evidence(
        governor, window, false, false, static_cast<int>(NativePrimeFence::Unsupported), action, requested, stable);
}

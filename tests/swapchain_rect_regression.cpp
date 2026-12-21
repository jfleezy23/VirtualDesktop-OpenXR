#include "../virtualdesktop-openxr/utils.h"

#include <limits>

int main() {
    const auto maxExtent = std::numeric_limits<int32_t>::max();
    const struct {
        const char* description;
        XrRect2Di rect;
        bool valid;
    } cases[]{
        {"full image", {{0, 0}, {64, 48}}, true},
        {"ends at the bottom-right edge", {{63, 47}, {1, 1}}, true},
        {"off the right edge", {{63, 47}, {2, 1}}, false},
        {"off the bottom edge", {{63, 47}, {1, 2}}, false},
        {"negative origin", {{-1, 0}, {64, 48}}, false},
        {"zero extent", {{0, 0}, {64, 0}}, false},
        {"maximum width from the left edge", {{0, 0}, {maxExtent, 48}}, false},
        {"right edge exceeds signed coordinate range", {{1, 0}, {maxExtent, 48}}, false},
        {"bottom edge exceeds signed coordinate range", {{0, 1}, {64, maxExtent}}, false},
    };

    ovrTextureSwapChainDesc swapchain{};
    swapchain.Width = 64;
    swapchain.Height = 48;
    unsigned failures{};
    for (const auto& test : cases) {
        const bool actual = virtualdesktop_openxr::utils::isValidSwapchainRect(swapchain, test.rect);
        if (actual != test.valid) {
            std::cerr << "FAIL: " << test.description << '\n';
            ++failures;
        }
    }
    if (failures) {
        return 1;
    }
    std::cout << "PASS: " << std::size(cases) << " swapchain rectangle cases\n";
    return 0;
}

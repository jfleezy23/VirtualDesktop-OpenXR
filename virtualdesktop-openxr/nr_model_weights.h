#pragma once

namespace virtualdesktop_openxr {
    enum class NrWeights { StockB = 0, StrongBNba = 1, StrongBFf7r = 2, TwoPassFp8 = 3 };

    // NR provider selection belongs to the game process. It does not reload a live model.
    NrWeights requestedNrWeights();
    bool useCompositorFp8Weights();
    bool nrProviderInitializationRejected() noexcept;
    bool nrProviderUnavailableForFrame() noexcept;
} // namespace virtualdesktop_openxr

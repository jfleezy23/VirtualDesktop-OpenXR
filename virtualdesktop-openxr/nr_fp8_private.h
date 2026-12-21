#pragma once

#include <bcrypt.h>
#include <vector>

namespace ngx {
    using Fp8Init = BOOL(WINAPI*)(LPCWSTR);
    using Fp8Record = BOOL(WINAPI*)(ID3D12GraphicsCommandList*);
    struct Fp8Companion {
        Fp8Record begin{};
        Fp8Record end{};
        FARPROC getProcAddress{};
        uint64_t submittedPairs{};
    };
    inline Fp8Companion fp8;

    inline std::filesystem::path fp8Directory() {
        return virtualdesktop_openxr::dllHome / L"vdxr-fp8-private";
    }

    // The qualified schedule is specific to this exact Ada provider.
    inline constexpr std::array<UCHAR, 32> fp8ProviderDigest = {
        0xcd, 0xfa, 0x6c, 0x1e, 0xc7, 0x84, 0x86, 0x71, 0x82, 0x16, 0x4c, 0x78, 0x36, 0xf3, 0x24, 0xf0,
        0x87, 0xb5, 0xc9, 0xf3, 0x74, 0xd0, 0xc9, 0xfe, 0x46, 0xf5, 0x49, 0x99, 0xfe, 0xab, 0xf3, 0xed};

    inline constexpr std::array<UCHAR, 32> fp8CompanionDigest = {
        0x10, 0x57, 0x4e, 0x59, 0x41, 0x7c, 0x03, 0x05, 0xcb, 0x15, 0x6c, 0x36, 0x63, 0x76, 0xfe, 0x63,
        0xab, 0xe1, 0x23, 0x7e, 0x2c, 0xf9, 0x71, 0xe4, 0x9b, 0x7a, 0x48, 0x38, 0xbe, 0xe6, 0x28, 0x20};
    inline constexpr std::array<UCHAR, 32> fp8WeightsDigest = {
        0x34, 0x9a, 0x96, 0x65, 0xf2, 0x53, 0x22, 0xf5, 0x1e, 0x14, 0x06, 0x59, 0x10, 0x0d, 0xc0, 0x0f,
        0x87, 0x74, 0xe6, 0xe5, 0x26, 0xaa, 0x22, 0xd2, 0x65, 0xff, 0x2d, 0x35, 0x92, 0x60, 0x6b, 0xd5};
    inline constexpr std::array<UCHAR, 32> fp8ManifestDigest = {
        0x4a, 0xa0, 0x5a, 0x1d, 0xf9, 0x32, 0xbe, 0x06, 0x78, 0x22, 0x08, 0xad, 0xfe, 0xaa, 0xb5, 0xb6,
        0x41, 0x41, 0xb8, 0xa0, 0xaf, 0x2b, 0x66, 0x01, 0xbf, 0x5b, 0x40, 0x66, 0xbc, 0x59, 0x91, 0x90};

    inline wil::unique_handle lockVerifiedNrModel(const std::filesystem::path& path,
                                                  const std::array<UCHAR, 32>& expected) {
        wil::unique_hfile file(CreateFileW(
            path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        CHECK_MSG(file.get() != INVALID_HANDLE_VALUE, "Cannot open the selected NR provider");
        BCRYPT_HASH_HANDLE hash{};
        CHECK_MSG(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) >= 0,
                  "Cannot initialize NR provider hash");
        auto destroyHash = wil::scope_exit([&] { BCryptDestroyHash(hash); });
        std::vector<UCHAR> bytes(65536);
        DWORD length{};
        do {
            CHECK_MSG(ReadFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &length, nullptr) &&
                          (!length || BCryptHashData(hash, bytes.data(), length, 0) >= 0),
                      "Cannot read the selected NR provider");
        } while (length);
        std::array<UCHAR, 32> actual{};
        CHECK_MSG(BCryptFinishHash(hash, actual.data(), static_cast<ULONG>(actual.size()), 0) >= 0 &&
                      actual == expected,
                  "NR provider digest does not match the selected model");
        return wil::unique_handle(file.release());
    }

    inline void verifyFp8Package() {
        const auto directory = fp8Directory();
        CHECK_MSG(directory.is_absolute(), "Two-pass FP8 package path is not absolute");
        // Admission affects native placement. Inspect bytes without loading a model or driver.
        lockVerifiedNrModel(directory / L"vdxr-fp8-provider.dll", fp8CompanionDigest);
        lockVerifiedNrModel(directory / L"fp8_set5.txt", fp8ManifestDigest);
        lockVerifiedNrModel(directory / L"fp8_set5.bin", fp8WeightsDigest);
        lockVerifiedNrModel(directory.parent_path() / L"nvngx_dlssnr.dll", fp8ProviderDigest);
    }

    inline void prepareFp8() {
        if (fp8.getProcAddress)
            return;
        const auto folder = fp8Directory();
        const auto path = folder / L"vdxr-fp8-provider.dll";
        // Hold the verified companion across LoadLibrary. Its Init pins the verified weight assets.
        const auto verified = lockVerifiedNrModel(path, fp8CompanionDigest);
        wil::unique_hmodule candidate(
            LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
        CHECK_MSG(candidate.get(), "Cannot load the private FP8 weight loader");
        const auto getProcAddress = GetProcAddress(candidate.get(), "VdxrFp8GetProcAddress");
        const auto begin = reinterpret_cast<Fp8Record>(GetProcAddress(candidate.get(), "VdxrFp8Begin"));
        const auto end = reinterpret_cast<Fp8Record>(GetProcAddress(candidate.get(), "VdxrFp8End"));
        const auto init = reinterpret_cast<Fp8Init>(GetProcAddress(candidate.get(), "VdxrFp8Init"));
        CHECK_MSG(getProcAddress && begin && end && init, "Private FP8 weight loader is missing required exports");
        HMODULE pinned{};
        // The model may retain returned callbacks independently of the VDXR instance.
        CHECK_MSG(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                     reinterpret_cast<LPCWSTR>(getProcAddress),
                                     &pinned),
                  "Cannot retain the private FP8 weight loader");
        CHECK_MSG(init(folder.c_str()), "Private FP8 weights or NVIDIA callbacks failed admission");
        fp8 = {begin, end, getProcAddress};
    }
} // namespace ngx

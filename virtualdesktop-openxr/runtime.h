// MIT License
//
// Copyright(c) 2022-2024 Matthieu Bucchianeri
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this softwareand associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright noticeand this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#pragma once

#include <atomic>
#include <type_traits>

#include "framework/dispatch.gen.h"

#include "accessibility.h"
#include "auto_fg_policy.h"
#include "frame_generation.h"
#include "delivery_transport.h"
#include "live_status.h"
#include "utils.h"
#include "NrSpatialPipeline.h"

#include "BodyState.h"
#include <hand_simulation.h>
#include "trackers.h"

#include <RuntimeConfiguration.h>

namespace virtualdesktop_openxr {

    struct DepthEncodingTransform;

    using namespace virtualdesktop_openxr::utils;

    extern const std::string RuntimePrettyName;
    const std::string StandaloneRegPrefix = "SOFTWARE\\" REG_PREFIX;
#ifndef STANDALONE_RUNTIME
    // This shares the parent key with other Virtual Desktop values.
    const std::string RegPrefix = "SOFTWARE\\Virtual Desktop, Inc.\\OpenXR";
#else
    const std::string RegPrefix = StandaloneRegPrefix;
#endif

    // This class implements all APIs that the runtime supports.
    class OpenXrRuntime : public OpenXrApi {
      public:
        OpenXrRuntime();
        ~OpenXrRuntime();

        XrResult xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function);

        XrResult xrEnumerateInstanceExtensionProperties(const char* layerName,
                                                        uint32_t propertyCapacityInput,
                                                        uint32_t* propertyCountOutput,
                                                        XrExtensionProperties* properties) override;
        XrResult xrCreateInstance(const XrInstanceCreateInfo* createInfo, XrInstance* instance) override;
        XrResult xrDestroyInstance(XrInstance instance) override;
        XrResult xrGetInstanceProperties(XrInstance instance,
                                         XrInstanceProperties* instanceProperties,
                                         void* returnAddress) override;
        XrResult xrPollEvent(XrInstance instance, XrEventDataBuffer* eventData) override;
        XrResult xrResultToString(XrInstance instance, XrResult value, char buffer[XR_MAX_RESULT_STRING_SIZE]) override;
        XrResult xrStructureTypeToString(XrInstance instance,
                                         XrStructureType value,
                                         char buffer[XR_MAX_STRUCTURE_NAME_SIZE]) override;
        XrResult xrGetSystem(XrInstance instance, const XrSystemGetInfo* getInfo, XrSystemId* systemId) override;
        XrResult xrGetSystemProperties(XrInstance instance,
                                       XrSystemId systemId,
                                       XrSystemProperties* properties) override;
        XrResult xrEnumerateEnvironmentBlendModes(XrInstance instance,
                                                  XrSystemId systemId,
                                                  XrViewConfigurationType viewConfigurationType,
                                                  uint32_t environmentBlendModeCapacityInput,
                                                  uint32_t* environmentBlendModeCountOutput,
                                                  XrEnvironmentBlendMode* environmentBlendModes) override;
        XrResult xrCreateSession(XrInstance instance,
                                 const XrSessionCreateInfo* createInfo,
                                 XrSession* session) override;
        XrResult xrDestroySession(XrSession session) override;
        XrResult xrEnumerateReferenceSpaces(XrSession session,
                                            uint32_t spaceCapacityInput,
                                            uint32_t* spaceCountOutput,
                                            XrReferenceSpaceType* spaces) override;
        XrResult xrCreateReferenceSpace(XrSession session,
                                        const XrReferenceSpaceCreateInfo* createInfo,
                                        XrSpace* space) override;
        XrResult xrGetReferenceSpaceBoundsRect(XrSession session,
                                               XrReferenceSpaceType referenceSpaceType,
                                               XrExtent2Df* bounds) override;
        XrResult xrCreateActionSpace(XrSession session,
                                     const XrActionSpaceCreateInfo* createInfo,
                                     XrSpace* space) override;
        XrResult xrLocateSpace(XrSpace space, XrSpace baseSpace, XrTime time, XrSpaceLocation* location) override;
        XrResult xrLocateSpacesKHR(XrSession session,
                                   const XrSpacesLocateInfoKHR* locateInfo,
                                   XrSpaceLocationsKHR* spaceLocations) override;
        XrResult xrLocateSpaces(XrSession session,
                                const XrSpacesLocateInfo* locateInfo,
                                XrSpaceLocations* spaceLocations) override;
        XrResult xrDestroySpace(XrSpace space) override;
        XrResult xrEnumerateViewConfigurations(XrInstance instance,
                                               XrSystemId systemId,
                                               uint32_t viewConfigurationTypeCapacityInput,
                                               uint32_t* viewConfigurationTypeCountOutput,
                                               XrViewConfigurationType* viewConfigurationTypes) override;
        XrResult xrGetViewConfigurationProperties(XrInstance instance,
                                                  XrSystemId systemId,
                                                  XrViewConfigurationType viewConfigurationType,
                                                  XrViewConfigurationProperties* configurationProperties) override;
        XrResult xrEnumerateViewConfigurationViews(XrInstance instance,
                                                   XrSystemId systemId,
                                                   XrViewConfigurationType viewConfigurationType,
                                                   uint32_t viewCapacityInput,
                                                   uint32_t* viewCountOutput,
                                                   XrViewConfigurationView* views) override;
        XrResult xrEnumerateSwapchainFormats(XrSession session,
                                             uint32_t formatCapacityInput,
                                             uint32_t* formatCountOutput,
                                             int64_t* formats) override;
        XrResult xrCreateSwapchain(XrSession session,
                                   const XrSwapchainCreateInfo* createInfo,
                                   XrSwapchain* swapchain) override;
        XrResult xrDestroySwapchain(XrSwapchain swapchain) override;
        XrResult xrEnumerateSwapchainImages(XrSwapchain swapchain,
                                            uint32_t imageCapacityInput,
                                            uint32_t* imageCountOutput,
                                            XrSwapchainImageBaseHeader* images) override;
        XrResult xrAcquireSwapchainImage(XrSwapchain swapchain,
                                         const XrSwapchainImageAcquireInfo* acquireInfo,
                                         uint32_t* index) override;
        XrResult xrWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* waitInfo) override;
        XrResult xrReleaseSwapchainImage(XrSwapchain swapchain,
                                         const XrSwapchainImageReleaseInfo* releaseInfo) override;
        XrResult xrBeginSession(XrSession session, const XrSessionBeginInfo* beginInfo) override;
        XrResult xrEndSession(XrSession session) override;
        XrResult xrRequestExitSession(XrSession session) override;
        XrResult xrWaitFrame(XrSession session,
                             const XrFrameWaitInfo* frameWaitInfo,
                             XrFrameState* frameState) override;
        XrResult xrBeginFrame(XrSession session, const XrFrameBeginInfo* frameBeginInfo) override;
        XrResult xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) override;
        XrResult xrLocateViews(XrSession session,
                               const XrViewLocateInfo* viewLocateInfo,
                               XrViewState* viewState,
                               uint32_t viewCapacityInput,
                               uint32_t* viewCountOutput,
                               XrView* views) override;
        XrResult xrStringToPath(XrInstance instance, const char* pathString, XrPath* path) override;
        XrResult xrPathToString(XrInstance instance,
                                XrPath path,
                                uint32_t bufferCapacityInput,
                                uint32_t* bufferCountOutput,
                                char* buffer) override;
        XrResult xrCreateActionSet(XrInstance instance,
                                   const XrActionSetCreateInfo* createInfo,
                                   XrActionSet* actionSet) override;
        XrResult xrDestroyActionSet(XrActionSet actionSet) override;
        XrResult xrCreateAction(XrActionSet actionSet, const XrActionCreateInfo* createInfo, XrAction* action) override;
        XrResult xrDestroyAction(XrAction action) override;
        XrResult xrSuggestInteractionProfileBindings(
            XrInstance instance, const XrInteractionProfileSuggestedBinding* suggestedBindings) override;
        XrResult xrAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo* attachInfo) override;
        XrResult xrGetCurrentInteractionProfile(XrSession session,
                                                XrPath topLevelUserPath,
                                                XrInteractionProfileState* interactionProfile) override;
        XrResult xrGetActionStateBoolean(XrSession session,
                                         const XrActionStateGetInfo* getInfo,
                                         XrActionStateBoolean* state) override;
        XrResult xrGetActionStateFloat(XrSession session,
                                       const XrActionStateGetInfo* getInfo,
                                       XrActionStateFloat* state) override;
        XrResult xrGetActionStateVector2f(XrSession session,
                                          const XrActionStateGetInfo* getInfo,
                                          XrActionStateVector2f* state) override;
        XrResult xrGetActionStatePose(XrSession session,
                                      const XrActionStateGetInfo* getInfo,
                                      XrActionStatePose* state) override;
        XrResult xrSyncActions(XrSession session, const XrActionsSyncInfo* syncInfo) override;
        XrResult xrEnumerateBoundSourcesForAction(XrSession session,
                                                  const XrBoundSourcesForActionEnumerateInfo* enumerateInfo,
                                                  uint32_t sourceCapacityInput,
                                                  uint32_t* sourceCountOutput,
                                                  XrPath* sources) override;
        XrResult xrGetInputSourceLocalizedName(XrSession session,
                                               const XrInputSourceLocalizedNameGetInfo* getInfo,
                                               uint32_t bufferCapacityInput,
                                               uint32_t* bufferCountOutput,
                                               char* buffer) override;
        XrResult xrApplyHapticFeedback(XrSession session,
                                       const XrHapticActionInfo* hapticActionInfo,
                                       const XrHapticBaseHeader* hapticFeedback) override;
        XrResult xrStopHapticFeedback(XrSession session, const XrHapticActionInfo* hapticActionInfo) override;
        XrResult xrGetVulkanInstanceExtensionsKHR(XrInstance instance,
                                                  XrSystemId systemId,
                                                  uint32_t bufferCapacityInput,
                                                  uint32_t* bufferCountOutput,
                                                  char* buffer) override;
        XrResult xrGetVulkanDeviceExtensionsKHR(XrInstance instance,
                                                XrSystemId systemId,
                                                uint32_t bufferCapacityInput,
                                                uint32_t* bufferCountOutput,
                                                char* buffer) override;
        XrResult xrGetVulkanGraphicsDeviceKHR(XrInstance instance,
                                              XrSystemId systemId,
                                              VkInstance vkInstance,
                                              VkPhysicalDevice* vkPhysicalDevice) override;
        XrResult xrGetVulkanGraphicsRequirementsKHR(XrInstance instance,
                                                    XrSystemId systemId,
                                                    XrGraphicsRequirementsVulkanKHR* graphicsRequirements) override;
        XrResult xrGetD3D11GraphicsRequirementsKHR(XrInstance instance,
                                                   XrSystemId systemId,
                                                   XrGraphicsRequirementsD3D11KHR* graphicsRequirements) override;
        XrResult xrGetD3D12GraphicsRequirementsKHR(XrInstance instance,
                                                   XrSystemId systemId,
                                                   XrGraphicsRequirementsD3D12KHR* graphicsRequirements) override;
        XrResult xrGetVisibilityMaskKHR(XrSession session,
                                        XrViewConfigurationType viewConfigurationType,
                                        uint32_t viewIndex,
                                        XrVisibilityMaskTypeKHR visibilityMaskType,
                                        XrVisibilityMaskKHR* visibilityMask) override;
        XrResult xrConvertWin32PerformanceCounterToTimeKHR(XrInstance instance,
                                                           const LARGE_INTEGER* performanceCounter,
                                                           XrTime* time) override;
        XrResult xrConvertTimeToWin32PerformanceCounterKHR(XrInstance instance,
                                                           XrTime time,
                                                           LARGE_INTEGER* performanceCounter) override;
        XrResult xrConvertTimespecTimeToTimeKHR(XrInstance instance,
                                                const struct timespec* timespecTime,
                                                XrTime* time) override;
        XrResult xrConvertTimeToTimespecTimeKHR(XrInstance instance,
                                                XrTime time,
                                                struct timespec* timespecTime) override;
        XrResult xrCreateVulkanInstanceKHR(XrInstance instance,
                                           const XrVulkanInstanceCreateInfoKHR* createInfo,
                                           VkInstance* vulkanInstance,
                                           VkResult* vulkanResult) override;
        XrResult xrCreateVulkanDeviceKHR(XrInstance instance,
                                         const XrVulkanDeviceCreateInfoKHR* createInfo,
                                         VkDevice* vulkanDevice,
                                         VkResult* vulkanResult) override;
        XrResult xrGetVulkanGraphicsDevice2KHR(XrInstance instance,
                                               const XrVulkanGraphicsDeviceGetInfoKHR* getInfo,
                                               VkPhysicalDevice* vulkanPhysicalDevice) override;
        XrResult xrGetVulkanGraphicsRequirements2KHR(XrInstance instance,
                                                     XrSystemId systemId,
                                                     XrGraphicsRequirementsVulkanKHR* graphicsRequirements) override;
        XrResult xrGetOpenGLGraphicsRequirementsKHR(XrInstance instance,
                                                    XrSystemId systemId,
                                                    XrGraphicsRequirementsOpenGLKHR* graphicsRequirements) override;
        XrResult xrEnumerateDisplayRefreshRatesFB(XrSession session,
                                                  uint32_t displayRefreshRateCapacityInput,
                                                  uint32_t* displayRefreshRateCountOutput,
                                                  float* displayRefreshRates) override;
        XrResult xrGetDisplayRefreshRateFB(XrSession session, float* displayRefreshRate) override;
        XrResult xrRequestDisplayRefreshRateFB(XrSession session, float displayRefreshRate) override;
        XrResult xrCreateHandTrackerEXT(XrSession session,
                                        const XrHandTrackerCreateInfoEXT* createInfo,
                                        XrHandTrackerEXT* handTracker) override;
        XrResult xrDestroyHandTrackerEXT(XrHandTrackerEXT handTracker) override;
        XrResult xrLocateHandJointsEXT(XrHandTrackerEXT handTracker,
                                       const XrHandJointsLocateInfoEXT* locateInfo,
                                       XrHandJointLocationsEXT* locations) override;
        XrResult xrGetAudioOutputDeviceGuidOculus(XrInstance instance,
                                                  wchar_t buffer[XR_MAX_AUDIO_DEVICE_STR_SIZE_OCULUS]) override;
        XrResult xrGetAudioInputDeviceGuidOculus(XrInstance instance,
                                                 wchar_t buffer[XR_MAX_AUDIO_DEVICE_STR_SIZE_OCULUS]) override;
        XrResult xrCreateEyeTrackerFB(XrSession session,
                                      const XrEyeTrackerCreateInfoFB* createInfo,
                                      XrEyeTrackerFB* eyeTracker) override;
        XrResult xrDestroyEyeTrackerFB(XrEyeTrackerFB eyeTracker) override;
        XrResult xrGetEyeGazesFB(XrEyeTrackerFB eyeTracker,
                                 const XrEyeGazesInfoFB* gazeInfo,
                                 XrEyeGazesFB* eyeGazes) override;
        XrResult xrCreateFaceTrackerFB(XrSession session,
                                       const XrFaceTrackerCreateInfoFB* createInfo,
                                       XrFaceTrackerFB* faceTracker) override;
        XrResult xrDestroyFaceTrackerFB(XrFaceTrackerFB faceTracker) override;
        XrResult xrGetFaceExpressionWeightsFB(XrFaceTrackerFB faceTracker,
                                              const XrFaceExpressionInfoFB* expressionInfo,
                                              XrFaceExpressionWeightsFB* expressionWeights) override;
        XrResult xrCreateFaceTracker2FB(XrSession session,
                                        const XrFaceTrackerCreateInfo2FB* createInfo,
                                        XrFaceTracker2FB* faceTracker);
        XrResult xrDestroyFaceTracker2FB(XrFaceTracker2FB faceTracker);
        XrResult xrGetFaceExpressionWeights2FB(XrFaceTracker2FB faceTracker,
                                               const XrFaceExpressionInfo2FB* expressionInfo,
                                               XrFaceExpressionWeights2FB* expressionWeights);
        XrResult xrCreateBodyTrackerFB(XrSession session,
                                       const XrBodyTrackerCreateInfoFB* createInfo,
                                       XrBodyTrackerFB* bodyTracker) override;
        XrResult xrDestroyBodyTrackerFB(XrBodyTrackerFB bodyTracker) override;
        XrResult xrLocateBodyJointsFB(XrBodyTrackerFB bodyTracker,
                                      const XrBodyJointsLocateInfoFB* locateInfo,
                                      XrBodyJointLocationsFB* locations) override;
        XrResult xrGetBodySkeletonFB(XrBodyTrackerFB bodyTracker, XrBodySkeletonFB* skeleton) override;
        XrResult xrRequestBodyTrackingFidelityMETA(XrBodyTrackerFB bodyTracker,
                                                   const XrBodyTrackingFidelityMETA fidelity) override;
        XrResult xrSuggestBodyTrackingCalibrationOverrideMETA(
            XrBodyTrackerFB bodyTracker, const XrBodyTrackingCalibrationInfoMETA* calibrationInfo) override;
        XrResult xrResetBodyTrackingCalibrationMETA(XrBodyTrackerFB bodyTracker) override;
        XrResult xrEnumerateViveTrackerPathsHTCX(XrInstance instance,
                                                 uint32_t pathCapacityInput,
                                                 uint32_t* pathCountOutput,
                                                 XrViveTrackerPathsHTCX* paths) override;

      private:
        friend struct RuntimeInputRegression;
        friend struct RuntimeFrameGenerationRegression;

        struct SettingsWatcherState {
            wil::unique_handle event;
            wil::unique_hkey key;
            std::mutex mutex;
            OpenXrRuntime* owner{nullptr};
            bool stopped{false};

            void notify(PTP_WAIT wait);
            void detach(PTP_WAIT wait);
            static void CALLBACK callback(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT wait, TP_WAIT_RESULT) noexcept;
        };
        void stopRegistryWatcher();

        struct Extension {
            const char* extensionName;
            uint32_t extensionVersion;
        };

        struct SwapchainSlice {
            struct AlphaCorrection {
                XrRect2Di viewport;
                bool clearAlpha;
                bool premultiplyAlpha;
            };
            ovrTextureSwapChain ovrSwapchain{nullptr};
            // Immutable dimensions of an owned precompositor output generation.
            ovrSizei resolution{};
            std::vector<ComPtr<ID3D11Texture2D>> images;
            std::vector<ComPtr<ID3D12Resource>> dlssnrImages;
            int lastCommittedIndex{-1};
            // A deferred input index does not prove that the native chain was committed.
            bool hasCommittedImage{false};
            // Copied pixels are corrected once per region, until the next raw copy/resolve.
            bool hasCopyForPreprocessing{false};
            std::vector<AlphaCorrection> alphaCorrections;

            // Resources for copy/resolve/pre-processing.
            std::vector<ComPtr<ID3D11ShaderResourceView>> srvs;
            std::vector<ComPtr<ID3D11UnorderedAccessView>> uavs;
            std::vector<ComPtr<ID3D11RenderTargetView>> rtvs;
            std::vector<ComPtr<ID3D11DepthStencilView>> dsvs;
        };

        struct IntermediateTexture {
            ComPtr<ID3D11Texture2D> image;
            ComPtr<ID3D11ShaderResourceView> srv;
            ComPtr<ID3D11UnorderedAccessView> uav;
        };

        struct Swapchain {
            // The OVR swapchain objects and images we return to the application.
            SwapchainSlice appSwapchain;
            int ovrSwapchainLength{0};

            // For texture arrays and multisample swapchains, we must resolve into another swapchain that will actually
            // be used by OVR.
            std::vector<SwapchainSlice> resolvedSlices;

            // The last manipulated swapchain image index.
            std::deque<int> acquiredIndices;
            int lastWaitedIndex{-1};
            int lastReleasedIndex{-1};
            uint64_t releaseSerial{}; // Protected by m_swapchainsMutex.
            bool dirty{false};
            uint32_t nextIndex{0};

            // For precompositor needs (drawing our own stereo projection).
            SwapchainSlice stereoProjection[xr::StereoView::Count];
            IntermediateTexture intermediate[xr::StereoView::Count];
            // Different projection layers may share the same input color swapchain.
            std::map<uint32_t, std::array<SwapchainSlice, xr::StereoView::Count>> depthProjection;

            // Whether a static image swapchain has been acquired at least once.
            bool frozen{false};

            // Resources needed for interop.
            std::vector<ComPtr<ID3D11Texture2D>> d3d11Images;
            // NT exports are owned by the swapchain; import APIs only borrow them.
            std::vector<wil::unique_handle> ntTextureHandles;
            // Resolved NR inputs may differ from app images. Retain their identities and one NT export per resource.
            std::map<IUnknown*, std::pair<ComPtr<IUnknown>, wil::unique_handle>> dlssnrNtTextureHandles;
            std::vector<ComPtr<ID3D12Resource>> d3d12Images;
            std::vector<VkDeviceMemory> vkDeviceMemory;
            std::vector<VkImage> vkImages;
            std::vector<GLuint> glMemory;
            std::vector<GLuint> glImages;

            // Information recorded at creation.
            XrSwapchainCreateInfo xrDesc;
            DXGI_FORMAT dxgiFormatForSubmission{DXGI_FORMAT_UNKNOWN};
            ovrTextureSwapChainDesc ovrDesc;
        };

        struct DlssnrSettings {
            bool enabled{false};
            int style{0};
            float intensity{1.f};
            float localToneStrength{0.2f};
            float localStructureStrength{0.7f};
            float skinStructureStrength{0.5f};
            float foveationSize{0.66f};
            uint32_t processingResolution{100};
        };

        struct FrameGenerationSourceLedger {
            uint64_t epoch{}, serial{}, historyEpoch{};
            FrameGeneration* owner{};
            XrSpace space{XR_NULL_HANDLE};
            std::array<XrSwapchainSubImage, 2> releasedViews{};
            std::array<int, 2> releasedIndices{};
            std::array<ComPtr<ID3D11Texture2D>, 2> colours;
            std::array<D3D11_TEXTURE2D_DESC, 2> descriptions{};
            std::array<VDXRFG_RectV1, 2> rects{};
            DlssnrSettings settings;
            float sharpen{};
            bool srgb{};
        };

        using SwapchainImageList = std::vector<std::pair<Swapchain*, uint32_t>>;

        struct PrecompositorState {
            std::array<ComPtr<ID3D11Texture2D>, xr::StereoView::Count> finalColour;
            // Actual images written by resolve/alignment, before their chains
            // can advance. Only the first projection can enter FG.
            std::array<ComPtr<ID3D11Texture2D>, xr::StereoView::Count> finalDepth;
            std::array<FrameGenerationDepthSource, xr::StereoView::Count> originalFgDepth;
            std::array<ovrTextureSwapChain, xr::StereoView::Count> pendingDepthCommits{};
            // NR plus the two final sharpen/upscale outputs. Commit only final
            // chains actually sent down the legacy path.
            std::array<ovrTextureSwapChain, 3> pendingColourCommits{};
            DlssnrSettings dlssnrSettings;
            float sharpenFactor{0.f};
            // Producer-scoped permission; never a worker or capacity-admission flag.
            bool earlyNrPermission{};
            bool nrFallbackReadsApplicationImages{};
            std::optional<bool> syncGpuWorkOverride;
            std::optional<bool> compositorDepthOverride;
            // State for the current frame.
            // Ordered unique lists retain capacity across frames. The drain
            // snapshot stays independent while resolve removes pending entries.
            SwapchainImageList resolvedSwapchainImages;
            SwapchainImageList pendingSwapchainCommits;
            SwapchainImageList pendingCommitSnapshot;
            XrTime displayTime{0};
            bool isProj0SRGB{false};
            bool isFirstProjectionLayer{true};
            uint32_t layerIndex{0};
        };

        struct Space {
            // Information recorded at creation.
            XrReferenceSpaceType referenceType;
            XrAction action{XR_NULL_HANDLE};
            XrPath subActionPath{XR_NULL_PATH};
            XrPosef poseInSpace;
        };

        enum class ActionSourceIndex {
            Invalid = 0,
            X,
            XTouch,
            Y,
            YTouch,
            Menu,
            A,
            ATouch,
            B,
            BTouch,
            System,
            Squeeze,
            Trigger,
            TriggerTouch,
            Thumbstick,
            ThumbstickXY,
            ThumbstickX,
            ThumbstickY,
            ThumbstickTouch,
            ThumbrestTouch,
            Grip,
            Aim,
            Palm,

            Count
        };

        struct ActionSource {
            const float* floatValue{nullptr};

            const ovrVector2f* vector2fValue{nullptr};
            int vector2fIndex{-1};

            const uint32_t* buttonMap{nullptr};
            ovrButton buttonType;

            ActionSourceIndex sourceIndex = ActionSourceIndex::Invalid;
            std::string realPath;
        };

        struct ActionSet {
            std::string name;
            std::string localizedName;
            uint32_t priority;
            uint32_t effectivePriority;

            std::set<XrPath> subactionPaths;
            // Only consulted while this set is active. Null means all declared subaction paths.
            std::vector<XrPath> activeSubactionPaths{XR_NULL_PATH};

            // A copy of the input state. This is to handle when xrSyncActions() does not update all actionsets at once.
            ovrInputState cachedInputState{};
            uint64_t generation{0};
        };

        struct Action {
            XrActionType type;
            std::string name;
            std::string localizedName;

            XrActionSet actionSet{XR_NULL_HANDLE};
            // The aggregate query has its own history, independent of either hand.
            uint64_t lastChangedGeneration[xr::Side::Count + 1]{};

            float lastFloatValue[xr::Side::Count + 1]{};
            XrTime lastFloatValueChangedTime[xr::Side::Count + 1]{};

            XrVector2f lastVector2fValue[xr::Side::Count + 1]{};
            XrTime lastVector2fValueChangedTime[xr::Side::Count + 1]{};

            bool lastBoolValue[xr::Side::Count + 1]{};
            XrTime lastBoolValueChangedTime[xr::Side::Count + 1]{};

            std::set<XrPath> subactionPaths;
            std::map<std::string, ActionSource> actionSources;
        };

        struct Haptic {
            std::chrono::high_resolution_clock::time_point startTime{};
            float frequency{0.f};
            float amplitude{0.f};
            int64_t duration{0};
        };

        struct HandTracker {
            int side;
            bool useOpticalTracking{true};
            bool useHandJointsSimulation{false};
        };

        struct EyeTracker {};

        struct FaceTracker {
            bool canUseVisualSource{true};
        };

        struct BodyTracker {
            bool useFullBody{false};
            XrBodyTrackingFidelityMETA maxFidelity{XR_BODY_TRACKING_FIDELITY_LOW_META};
        };

        enum class EyeTracking {
            None = 0,
            Mmf,
            Simulated,
        };

        // instance.cpp
        void initializeExtensionsTable();
        XrTime ovrTimeToXrTime(double ovrTime) const;
        double xrTimeToOvrTime(XrTime xrTime) const;
        std::optional<int> getSetting(const std::string& value) const;

        // system.cpp
        bool initializeOVR();
        void identifyVirtualDesktop();
        void enterVisibleMode();
        bool ensureOVRSession();
        void initializeSystem();
        void initializeBodyTrackingMmf();
        void bodyStateWatcherThread();

        // session.cpp
        void updateSessionState(bool forceSendEvent = false);
        void refreshSettings();

        // action.cpp
        void rebindControllerActions(int side);
        std::string getXrPath(XrPath path) const;
        XrPath stringToPath(const std::string& path, bool validate = false);
        int getActionSide(const std::string& fullPath, bool allowExtraPaths = false) const;
        bool isActionSourceActive(const ActionSet& actionSet, const std::string& fullPath) const;
        size_t getActionSourcePriorityIndex(const std::string& fullPath, ActionSourceIndex sourceIndex) const;
        bool isActionEyeTracker(const std::string& fullPath) const;

        // mappings.cpp
        void initializeRemappingTables();
        bool mapPathToTouchControllerInputState(const Action& xrAction,
                                                const std::string& path,
                                                ActionSource& source) const;
        std::string getTouchControllerLocalizedSourceName(const std::string& path) const;
        std::string getViveTrackerLocalizedSourceName(const std::string& path) const;
        std::optional<std::string> remapSimpleControllerToTouchController(const std::string& path) const;
        std::optional<std::string> remapMicrosoftMotionControllerToTouchController(const std::string& path) const;
        std::optional<std::string> remapViveControllerToTouchController(const std::string& path) const;
        std::optional<std::string> remapIndexControllerToTouchController(const std::string& path) const;

        // space.cpp
        XrResult xrLocateSpacesCommon(XrSession session,
                                      const XrSpacesLocateInfoKHR* locateInfo,
                                      XrSpaceLocationsKHR* spaceLocations);
        XrResult locateSpaceAtPrediction(
            XrSpace space, XrSpace baseSpace, XrTime time, XrSpaceLocation* location, XrTime prediction);
        XrSpaceLocationFlags locateSpace(const Space& xrSpace,
                                         const Space& xrBaseSpace,
                                         XrTime time,
                                         XrPosef& pose,
                                         XrSpaceVelocity* velocity = nullptr,
                                         XrEyeGazeSampleTimeEXT* gazeSampleTime = nullptr,
                                         std::optional<XrTime> prediction = std::nullopt) const;
        XrSpaceLocationFlags locateSpaceToOrigin(const Space& xrSpace,
                                                 XrTime time,
                                                 XrPosef& pose,
                                                 XrSpaceVelocity* velocity,
                                                 XrEyeGazeSampleTimeEXT* gazeSampleTime,
                                                 std::optional<XrTime> prediction = std::nullopt) const;
        XrSpaceLocationFlags getHmdPose(XrTime time, XrPosef& pose, XrSpaceVelocity* velocity) const;
        XrSpaceLocationFlags getControllerPose(int side, XrTime time, XrPosef& pose, XrSpaceVelocity* velocity) const;
        XrSpaceLocationFlags getEyeTrackerPose(XrTime time, XrPosef& pose, XrEyeGazeSampleTimeEXT* sampleTime) const;
        float overrideIpd(XrPosef& leftEye, XrPosef& rightEye, float worldScale) const;
        void overrideIpd(ovrPosef& leftEye, ovrPosef& rightEye, float ipd) const;

        // eye_tracking.cpp
        bool getEyeGaze(XrTime time, bool getStateOnly, XrVector3f& unitVector, XrTime& sampleTime) const;

        // hand_tracking.cpp
        void processHandGestures(uint32_t side);
        bool getPinchPose(int side, const XrPosef& controllerPose, XrPosef& pose) const;

        // body_tracking.cpp
        int getTrackerIndex(const std::string& path) const;
        bool isTrackerEnabled(uint32_t index) const;
        XrSpaceLocationFlags getBodyJointPose(XrFullBodyJointMETA joint, XrTime time, XrPosef& pose) const;

        // frame.cpp
        enum class LayerStage { Complete, Colour, Pose };
        XrResult handleProjectionLayer(const XrCompositionLayerProjection& proj,
                                       ovrLayer_Union& layer,
                                       std::unique_lock<std::mutex>* producerLease = nullptr,
                                       LayerStage stage = LayerStage::Complete);
        XrResult handleQuadCylinderLayer(const XrCompositionLayerQuad& quad,
                                         const XrCompositionLayerCylinderKHR& cylinder,
                                         ovrLayer_Union& layer,
                                         LayerStage stage = LayerStage::Complete);
        XrResult handleCubeLayer(const XrCompositionLayerCubeKHR& cube,
                                 ovrLayer_Union& layer,
                                 LayerStage stage = LayerStage::Complete);
        void preprocessSwapchainImage(Swapchain& xrSwapchain,
                                      uint32_t layerIndex,
                                      uint32_t slice,
                                      XrCompositionLayerFlags compositionFlags,
                                      XrRect2Di viewport);
        void ensurePreprocessResources();
        void asyncSubmissionThread();
        void waitForAsyncSubmissionIdle(bool doRunningStart = false, double predictedFrameDuration = 0.);

        // d3d11_native.cpp
        XrResult initializeD3D11(const XrGraphicsBindingD3D11KHR& d3dBindings);
        void cleanupD3D11();
        void initializeSubmissionDevice(const std::string& appGraphicsApi);
        void initializeSubmissionResources();
        void cleanupSubmissionDevice();
        void initializeRuntimeDelivery();
        ovrResult createSubmissionSwapchain(
            ovrSession, IUnknown*, const ovrTextureSwapChainDesc*, ovrTextureSwapChain*, bool nativeOnly = false) const;
        ovrResult submissionSwapchainLength(ovrSession, ovrTextureSwapChain, int*) const;
        ovrResult submissionSwapchainDescription(ovrSession, ovrTextureSwapChain, ovrTextureSwapChainDesc*) const;
        ovrResult submissionSwapchainIndex(ovrSession, ovrTextureSwapChain, int*) const;
        ovrResult submissionSwapchainBuffer(ovrSession, ovrTextureSwapChain, int, REFIID, void**) const;
        ovrResult commitSubmissionSwapchain(ovrSession, ovrTextureSwapChain) const;
        void destroySubmissionSwapchain(ovrSession, ovrTextureSwapChain) const;
        DeliveryTransport::Batch prepareDeliveryLayers(const std::vector<ovrLayer_Union>&, uint64_t);
        ID3D11Device5* presentationDevice() const;
        ID3D11DeviceContext4* presentationContext() const;
        template <typename F>
        decltype(auto) nativeRenderingCall(F&& operation,
                                           const char* name = "NativeRendering",
                                           long long nativeId = -1) const {
            auto lease =
                m_deliveryTransport ? m_deliveryTransport->sdkLease(name, nativeId) : DeliveryTransport::SdkLease{};
            if (!lease.tracing())
                return operation();
            lease.enterCall();
            if constexpr (std::is_void_v<decltype(operation())>) {
                operation();
                lease.leaveCall();
                return;
            } else {
                decltype(auto) result = operation();
                lease.leaveCall();
                return result;
            }
        }
        ovrResult waitToBeginSubmissionFrame(ovrSession, long long) const;
        ovrResult beginSubmissionFrame(ovrSession, long long) const;
        ovrResult endSubmissionFrame(ovrSession,
                                     long long,
                                     const ovrViewScaleDesc*,
                                     const ovrLayerHeader* const*,
                                     unsigned,
                                     uint64_t sourceSerial = 0,
                                     FrameGenerationRole selectedRole = FrameGenerationRole::real);
        void cleanupSessionResources();
        void ensureAppSwapchainImages(Swapchain& xrSwapchain);
        std::vector<HANDLE> getSwapchainImages(Swapchain& xrSwapchain);
        XrResult getSwapchainImagesD3D11(Swapchain& xrSwapchain, XrSwapchainImageD3D11KHR* d3d11Images, uint32_t count);
        void resolveSwapchainImage(Swapchain& xrSwapchain,
                                   uint32_t slice,
                                   SwapchainImageList& resolved,
                                   bool skipCommit = false,
                                   bool forcePrivateSource = false);
        void ensureSwapchainSliceResources(Swapchain& xrSwapchain,
                                           uint32_t slice,
                                           bool forcePrivateSource = false) const;
        void ensureSwapchainPrecompositorResources(Swapchain& xrSwapchain, const ovrSizei& resolution);
        void populateSwapchainSlice(const Swapchain& xrSwapchain,
                                    const ovrTextureSwapChainDesc& desc,
                                    SwapchainSlice& slice,
                                    uint32_t sliceIndex,
                                    const char* debugName) const;
        void flushD3D11Context();
        void flushSubmissionContext();
        void serializeD3D11Frame(std::unique_lock<std::mutex>* producerLease = nullptr, uint64_t earlyAppFence = 0);
        void waitOnSubmissionDevice(std::unique_lock<std::mutex>* producerLease = nullptr);
        bool requireNTHandleSharing() const;

        // d3d12_interop.cpp
        XrResult initializeD3D12(const XrGraphicsBindingD3D12KHR& d3dBindings);
        void cleanupD3D12();
        bool isD3D12Session() const;
        XrResult getSwapchainImagesD3D12(Swapchain& xrSwapchain, XrSwapchainImageD3D12KHR* d3d12Images, uint32_t count);
        void flushD3D12CommandQueue();
        void serializeD3D12Frame(std::unique_lock<std::mutex>* producerLease = nullptr);

        // vulkan_interop.cpp
        XrResult initializeVulkan(const XrGraphicsBindingVulkanKHR& vkBindings);
        void initializeVulkanDispatch(VkInstance instance);
        void cleanupVulkan();
        bool isVulkanSession() const;
        XrResult getSwapchainImagesVulkan(Swapchain& xrSwapchain, XrSwapchainImageVulkanKHR* vkImages, uint32_t count);
        void cleanupSwapchainImagesVulkan(Swapchain& xrSwapchain);
        void flushVulkanCommandQueue();
        void serializeVulkanFrame();

        // opengl_interop.cpp
        XrResult initializeOpenGL(const XrGraphicsBindingOpenGLWin32KHR& glBindings);
        void initializeOpenGLDispatch();
        void cleanupOpenGL();
        bool isOpenGLSession() const;
        XrResult getSwapchainImagesOpenGL(Swapchain& xrSwapchain, XrSwapchainImageOpenGLKHR* glImages, uint32_t count);
        void cleanupSwapchainImagesOpenGL(Swapchain& xrSwapchain);
        void flushOpenGLContext();
        void serializeOpenGLFrame();

        // precompositor.cpp
        void upscaler(const XrSwapchainSubImage** subImages, ovrLayerEyeFov& layer);
        void alignDepthLayer(const XrSwapchainSubImage** color,
                             const XrSwapchainSubImage** depth,
                             const XrCompositionLayerDepthInfoKHR* const* depthMetadata,
                             ovrLayerEyeFovDepth& layer);
        void initializePrecompositorResources();

        // visibility_mask.cpp
        void convertSteamVRToOpenXRHiddenMesh(const ovrFovPort& fov, XrVector2f* vertices, uint32_t count) const;

        // mirror_window.cpp
        void createMirrorWindow();
        void updateMirrorWindow(bool preferSRGB = false);
        LRESULT CALLBACK mirrorWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        friend LRESULT CALLBACK wndProcWrapper(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

        // dlssnr.cpp
        // Only thrown while recording an NR list that has not been submitted.
        struct NrModelRecordingRejected final : std::runtime_error {
            using std::runtime_error::runtime_error;
        };
        [[noreturn]] void rejectNrRecording(const char* stage, uint32_t eye, NVSDK_NGX_Result result);
        bool initializeDlssnrResources();
        void observePrivateNrRawFrame(const XrFrameEndInfo& info);
        void cleanupDlssnrResources();
        void retainDlssnrRuntimeOnCleanupFailure() noexcept;
        void unloadDlssnrModule();
        void createDlssnrFeature(uint32_t eye, const ovrSizei& resolution, ID3D12GraphicsCommandList* commands);
        void evaluateDlssnrFeature(uint32_t eye, ID3D12GraphicsCommandList* commands);
        void observeFp8NrPair(const ovrSizei& left, const ovrSizei& right, uint64_t fence) const;
        void releaseDlssnrFeatures();
        bool upliftSpatialLayer(const XrSwapchainSubImage** views,
                                const XrSwapchainSubImage** depth,
                                const bool* depthInverted,
                                ovrLayerEyeFov& layer,
                                bool finalColour,
                                std::unique_lock<std::mutex>* producerLease = nullptr);
        void ensureDlssnrSwapchainResources(ovrTextureFormat format, const ovrSizei& resolution);
        void ensureSwapchainDlssnrResources(Swapchain& xrSwapchain, uint32_t slice);
        void recoverNeuralRendering();
        void upliftLayer(const XrSwapchainSubImage** views,
                         const XrSwapchainSubImage** depth,
                         const bool* depthInverted,
                         ovrLayerEyeFov& layer,
                         bool finalColour,
                         std::unique_lock<std::mutex>* producerLease = nullptr);

        // Instance & OVR state.
        uint32_t m_apiMinor{0};
        bool m_isOVRLoaded{false};
        bool m_useOculusRuntime{false};
        wil::unique_hmodule m_OVRlay;
        ovrSession m_ovrSession{nullptr};
        bool m_instanceCreated{false};
        bool m_systemCreated{false};
        std::vector<Extension> m_extensionsTable;
        bool m_graphicsRequirementQueried{false};
        LUID m_adapterLuid{};
        float m_displayRefreshRate{0};
        float m_displayRefreshRateChanged{0};
        double m_idealFrameDuration{0};
        double m_predictedFrameDuration{0};
        ovrHmdDesc m_cachedHmdInfo{};
        ovrEyeRenderDesc m_cachedEyeInfo[xr::StereoView::Count]{};
        mutable std::optional<float> m_lastKnownFloorHeight; // protected by m_trackingCacheMutex
        LARGE_INTEGER m_qpcFrequency{};
        double m_ovrTimeFromQpcTimeOffset{0};
        double m_ovrTimeFromTimeSpecTimeOffset{0};
        XrPath m_stringIndex{0};
        using MappingFunction = std::function<bool(const Action&, XrPath, ActionSource&)>;
        using CheckValidPathFunction = std::function<bool(const std::string&)>;
        std::map<std::pair<std::string, std::string>, MappingFunction> m_controllerMappingTable;
        std::map<std::string, CheckValidPathFunction> m_controllerValidPathsTable;
        wil::unique_threadpool_wait m_registryWatcher;
        bool m_loggedResolution{false};
        std::string m_applicationName;
        std::string m_exeName;
        bool m_isUnity{false};
        bool m_useApplicationDeviceForSubmission{true};
        EyeTracking m_eyeTrackingType{EyeTracking::None};
        wil::unique_handle m_bodyStateFile;
        BodyTracking::BodyStateV2* m_bodyState{nullptr};
        bool m_supportsHandTracking{false};
        bool m_supportsFaceTracking{false};
        bool m_supportsBodyTracking{false};
        bool m_supportsFullBodyTracking{false};
        bool m_emulateViveTrackers{false};
        bool m_emulateIndexControllers{false};
        bool m_isTrackerDisabled[std::size(TrackerRoles)]{};
        bool m_isOculusXrPlugin{false};
        bool m_isConformanceTest{false};
        bool m_isOpenComposite{false};
        bool m_isLowVideoMemorySystem{false};
        ovrTextureSwapChain m_headlessSwapchain{nullptr};
        bool m_allowStaticSwapchainsReuse{false};
        bool m_forceSlowpathSwapchains{false};

        // Session state.
        bool m_isHeadless{false};
        ComPtr<ID3D11Device5> m_ovrSubmissionDevice;
        ComPtr<ID3D11DeviceContext4> m_ovrSubmissionContext;
        std::unique_ptr<DeliveryTransport> m_deliveryTransport;
        DeliveryTransport::Batch m_deliveryForFrame, m_deliveryForSubmission;
        std::array<DeliveryTransport::Batch, 2> m_fgDepthDelivery;
        ComPtr<ID3DDeviceContextState> m_ovrSubmissionContextState;
        ComPtr<ID3D11Fence> m_ovrSubmissionFence;
        // Submission work has its own timeline; application signals must not satisfy these waits.
        ComPtr<ID3D11Fence> m_ovrSubmissionCompletionFence;
        uint64_t m_submissionFenceValue{0};
        UINT m_gpuVendor{0};
        std::atomic<bool> m_syncGpuWorkInEndFrame{false};
        ComPtr<ID3D11SamplerState> m_linearClampSampler;
        ComPtr<ID3D11SamplerState> m_pointClampSampler;
        ComPtr<ID3D11DepthStencilState> m_noDepthReadState;
        ComPtr<ID3D11VertexShader> m_fullQuadVS;
        ComPtr<ID3D11PixelShader> m_resolveMultisampledDepthPS;
        ComPtr<ID3D11Buffer> m_resolveMultisampledDepthConstants;
        ComPtr<ID3D11ComputeShader> m_alphaCorrectShader;
        ComPtr<ID3D11Buffer> m_alphaCorrectConstants;
        ComPtr<ID3D11ComputeShader> m_sharpenShader;
        ComPtr<ID3D11ComputeShader> m_upscaleShader;
        ComPtr<ID3D11PixelShader> m_alignDepthShader;
        ComPtr<ID3D11Buffer> m_alignDepthConstants;
        ComPtr<ID3D11Buffer> m_upscalerConstants;
        ComPtr<IDXGISwapChain1> m_dxgiSwapchain;
        bool m_sessionCreated{false};
        bool m_sessionResourcesRequireCleanup{false};
        std::atomic<XrSessionState> m_sessionState{XR_SESSION_STATE_UNKNOWN};
        std::deque<std::pair<XrSessionState, double>> m_sessionEventQueue;
        ovrSessionStatus m_hmdStatus{};
        std::atomic<bool> m_sessionBegun{false};
        bool m_sessionLossPending{false};
        bool m_sessionStopping{false};
        bool m_sessionExiting{false};
        XrFovf m_cachedEyeFov[xr::StereoView::Count];
        std::shared_mutex m_actionsAndSpacesMutex;
        std::map<XrPath, std::string> m_strings; // protected by actionsAndSpacesMutex
        std::set<XrActionSet> m_actionSets;
        std::set<XrActionSet> m_actionSetsForCleanup;
        std::set<XrActionSet> m_attachedActionSets;
        std::set<XrAction> m_actions;
        std::set<XrAction> m_actionsForCleanup;
        std::shared_mutex m_handTrackersMutex;
        std::set<XrHandTrackerEXT> m_handTrackers;
        std::set<XrSpace> m_spaces;
        std::shared_mutex m_bodyTrackersMutex;
        std::set<XrEyeTrackerFB> m_eyeTrackers;
        std::set<XrFaceTrackerFB> m_faceTrackers;
        std::set<XrFaceTracker2FB> m_faceTrackers2;
        std::set<XrBodyTrackerFB> m_bodyTrackers;
        Space* m_originSpace{nullptr};
        Space* m_viewSpace{nullptr};
        std::map<std::string, std::vector<XrActionSuggestedBinding>> m_suggestedBindings;
        bool m_isControllerActive[xr::Side::Count]{false, false};
        std::string m_cachedControllerType[xr::Side::Count];
        XrPosef m_controllerAimOffset{xr::math::Pose::Identity()};
        XrPosef m_controllerGripOffset{xr::math::Pose::Identity()};
        XrPosef m_controllerPalmOffset{xr::math::Pose::Identity()};
        XrPosef m_controllerHandOffset{xr::math::Pose::Identity()};
        XrPosef m_controllerAimPose[xr::Side::Count];
        XrPosef m_controllerGripPose[xr::Side::Count];
        XrPosef m_controllerPalmPose[xr::Side::Count];
        XrPosef m_controllerHandPose[xr::Side::Count];
        bool m_quirkedControllerPoses{false};
        std::string m_localizedControllerType[xr::Side::Count];
        XrPath m_currentInteractionProfile[xr::Side::Count]{XR_NULL_PATH, XR_NULL_PATH};
        std::atomic<bool> m_currentInteractionProfileDirty{false};
        bool m_hasEyeTrackerBindings{false};
        bool m_hasViveTrackerBindings{false};
        Haptic m_currentVibration[xr::Side::Count];
        std::atomic<bool> m_shouldUseDepth{false};
        std::atomic<bool> m_useRunningStart{true};
        std::atomic<bool> m_useDeferredFrameWait{false};
        std::atomic<bool> m_jiggleViewRotations{false};
        MyHandSimulation m_handSimulation[xr::Side::Count];
        PrecompositorState m_precompositor;
        uint32_t m_shouldRecenter{false};
        XrTime m_recenterTime{0};
        float m_supersamplingFactor{1.f};
        float m_upscalingMultiplier{1.f};
        std::atomic<float> m_sharpenFactor{0.f};
        std::atomic<float> m_overrideWorldScale{1.f};
        std::atomic<float> m_overrideVisibilityMaskScale{1.f};
        std::atomic<uint32_t> m_visibilityMaskDirty{0};
        std::atomic<int64_t> m_controllerLingerTimeout{5'000'000'000};
        std::unique_ptr<AccessibilityHelper> m_accessibilityHelper;

        // Swapchains and other graphics stuff.
        std::mutex m_swapchainsMutex;
        std::set<XrSwapchain> m_swapchains;
        // Protected by m_swapchainsMutex. Unknown source-read completion cannot
        // grant the application image ownership again before session teardown.
        bool m_sourceReturnFailed{false};

        // Mirror window.
        std::atomic<bool> m_useMirrorWindow{false};
        std::mutex m_mirrorWindowMutex;
        HWND m_mirrorWindowHwnd{nullptr};
        bool m_mirrorWindowReady{false};
        std::thread m_mirrorWindowThread;
        ComPtr<IDXGISwapChain1> m_mirrorWindowSwapchain;
        ovrMirrorTexture m_ovrMirrorSwapChain{nullptr};
        ComPtr<ID3D11Texture2D> m_mirrorTexture;

        // Async submission thread.
        bool m_useAsyncSubmission{false};
        bool m_needStartAsyncSubmissionThread{false};
        // Worker readiness, frame ID, error, termination and timestamp share this mutex.
        bool m_terminateAsyncThread{false};
        bool m_asyncSubmissionReady{false};
        long long m_asyncNextFrameId{0};
        std::exception_ptr m_asyncSubmissionError;
        std::thread m_asyncSubmissionThread;
        std::mutex m_asyncSubmissionMutex;
        std::condition_variable m_asyncSubmissionCondVar;
        // Producer scratch is protected by the frame lock; publication swaps ownership with the worker.
        std::vector<ovrLayer_Union> m_layersForFrame;
        std::vector<ovrLayer_Union> m_layersForAsyncSubmission;
        std::chrono::high_resolution_clock::time_point m_lastWaitToBeginFrameTime{};

        live_status::Publisher m_liveStatus;
        live_status::Configuration m_liveConfiguration;
        live_status::Producer m_liveProducer;   // xrEndFrame owner
        live_status::Presenter m_livePresenter; // End owner, synchronous or worker for the entire session

        uint32_t m_frameGenerationMode{}; // Fixed mode or allocated capacity in an Auto session.
        bool m_autoFgEnabled{};
        bool m_autoNrStartupPending{}; // First NR resource setup attempt only, owned by xrEndFrame.
        std::array<std::pair<XrSwapchain, uint64_t>, 2> m_autoFgLastInputs{};
        std::atomic<uint32_t> m_autoFgNextMode{}, m_autoFgMaxMode{vdxr::auto_fg::DefaultMaxMode};
        uint32_t m_frameGenerationBackend{};
        uint32_t m_frameGenerationNvidiaFlowPreset{};
        uint32_t m_frameGenerationDepthMode{1};
        ComPtr<ID3D12Device> m_fgDevice;
        ComPtr<ID3D11Fence> m_fgSourceFence11;
        ComPtr<ID3D12Fence> m_fgSourceFence12;
        bool m_frameGenerationUnavailable{};
        bool m_fgDepthGuidanceRequested{};
        bool m_fgDepthModeFallbackWarned{};
        std::atomic<uint32_t> m_fgDesiredMultiplier{1};
        std::atomic<bool> m_fgNeedReprime{false};
        std::atomic<bool> m_fgTimelineReanchor{false};
        std::atomic<uint64_t> m_fgWorkerGroupNativeId{0}, m_fgPublishedEndNativeId{0};
        // Graphics/host methods use this lease. Queue waits never hold it.
        std::mutex m_fgContextMutex;
        // Protected by m_asyncSubmissionMutex. A grant ends at acquisition,
        // before the producer can yield its context for a GPU dependency.
        bool m_fgProducerContextWaiting{};
        void lockFrameGenerationProducerContext(std::unique_lock<std::mutex>& contextLease);
        wil::unique_handle m_fgProducerFenceEvent;
        void waitForFrameGenerationProducerFence(ID3D11Fence* fence,
                                                 uint64_t value,
                                                 std::unique_lock<std::mutex>* producerLease,
                                                 const char* dependency,
                                                 bool synchronousWait = false);
        // Protected by m_asyncSubmissionMutex. Legacy chains require full drain.
        bool m_fgActiveSubmission{}, m_fgActiveOwnedPixels{};
        std::unique_ptr<FrameGeneration> m_frameGeneration;
        FrameGenerationCadence m_frameGenerationCadence;
        PredictionReservation m_fgWaitedReservation, m_fgBegunReservation;
        uint64_t m_fgNextReservedNativeId{};
        int64_t m_fgLastReservedTime{}, m_fgPreviousCapturedTime{};
        uint64_t m_fgHistoryEpoch{}, m_fgPreviousHistoryEpoch{};
        uint64_t m_fgColourEpoch{};
        bool m_fgObservedVisible{}, m_fgObservedRecenter{};
        XrSpace m_fgPreviousSpace{XR_NULL_HANDLE};
        std::array<ovrFovPort, 2> m_fgPreviousFov{};
        float m_fgPreviousSharpen{};
        DlssnrSettings m_fgPreviousSettings;
        OwnedFrameTransaction m_fgTransactionForFrame, m_fgTransactionForSubmission;
        OwnedFrameTransaction m_fgFailedTransaction;
        std::vector<ovrLayer_Union> m_fgFailedLayers;
        // Synthetic roles live only in bank 0 and are owned by the serial worker.
        // Real B has two banks for producer precopy overlapping active presentation.
        std::array<std::array<SwapchainSlice, 4>, 2> m_fgPresentationBanks;
        struct FrameGenerationDepthBank {
            SwapchainSlice output;
            std::array<ComPtr<ID3D11Texture2D>, 2> sources;
            std::array<ComPtr<ID3D11Texture2D>, 2> inputCopies;
            std::array<ComPtr<ID3D11ShaderResourceView>, 2> srvs;
            int preparedImage{-1};
            uint64_t token{};
        };
        // Producer-owned snapshots share B's ticket bank and real-copy fence.
        // Keep every source/view/chain alive on unknown consumer completion.
        std::array<FrameGenerationDepthBank, 2> m_fgDepthPresentationBanks;
        bool m_fgDepthSnapshotForFrame{};
        bool m_fgDepthCompletionUnknown{};
        PredictionReservation m_fgReservationForSubmission;
        ovrSizei m_fgEyeResolution{};
        DXGI_FORMAT m_fgFormat{DXGI_FORMAT_UNKNOWN};
        static bool makeEarlyFrameGenerationViews(const Space& layerSpace,
                                                  const Space& originSpace,
                                                  const XrCompositionLayerProjectionView (&appViews)[2],
                                                  const ovrLayerEyeFov& finalizedColour,
                                                  std::array<VDXRFG_ViewV1, 2>& result) noexcept;
        HRESULT prepareEarlyFrameGeneration(const XrFrameEndInfo& info, FrameGenerationSourceLedger& ledger);
        bool frameGenerationSourcesMatch(const XrFrameEndInfo& info,
                                         const FinalProjectionInput& input,
                                         const FrameGenerationSourceLedger& ledger) const;
        bool prepareFrameGeneration(const XrFrameEndInfo& info, const FrameGenerationSourceLedger* ledger = nullptr);
        void snapshotFrameGenerationDepth(OwnedFrameTransaction& transaction, const ovrLayerEyeFovDepth& layer);
        void renderDepth(ID3D11ShaderResourceView* source,
                         ID3D11DepthStencilView* destination,
                         const XrRect2Di& sourceRect,
                         const ovrRecti& destinationRect);
        void renderDepth(ID3D11ShaderResourceView* source,
                         ID3D11DepthStencilView* destination,
                         const XrRect2Di& sourceRect,
                         const ovrRecti& destinationRect,
                         const DepthEncodingTransform& encoding);
        void protectFrameGenerationSources(bool ordinaryLayerReads = false);
        void orderApplicationAfterSourceReads(uint64_t complete);
        void cleanupFrameGeneration();
        void asyncFrameGenerationThread();
        void waitForFrameGenerationSourceOwnership(std::unique_lock<std::mutex>& frameLock);
        void waitForFrameGenerationCapacity();
        void noteFrameGenerationPresentationMiss() noexcept;

        // Body tracking thread.
        bool m_terminateBodyStateThread{false};
        std::thread m_bodyStateWatcherThread;
        mutable std::shared_mutex m_bodyStateMutex;
        wil::unique_handle m_bodyStateEvent;

        // Graphics API interop.
        ComPtr<ID3D11Device5> m_d3d11Device;
        ComPtr<ID3D11DeviceContext4> m_d3d11Context;
        ComPtr<ID3DDeviceContextState> m_d3d11ContextState;
        ComPtr<ID3D12Device> m_d3d12Device;
        ComPtr<ID3D12CommandQueue> m_d3d12CommandQueue;
        ComPtr<ID3D12CommandAllocator> m_d3d12CommandAllocator;
        ComPtr<ID3D12GraphicsCommandList> m_d3d12CommandList;
        VkInstance m_vkBootstrapInstance{VK_NULL_HANDLE};
        VkPhysicalDevice m_vkBootstrapPhysicalDevice{VK_NULL_HANDLE};
        VkInstance m_vkInstance{VK_NULL_HANDLE};
        VkDevice m_vkDevice{VK_NULL_HANDLE};
        VkCommandPool m_vkCmdPool{VK_NULL_HANDLE};
        VkCommandBuffer m_vkCmdBuffer{VK_NULL_HANDLE};
        // Pointers in the dispatcher must be initialized in initializeVulkanDispatch().
        VulkanDispatch m_vkDispatch;
        std::optional<VkAllocationCallbacks> m_vkAllocator;
        VkPhysicalDevice m_vkPhysicalDevice{VK_NULL_HANDLE};
        VkPhysicalDeviceMemoryProperties m_vkMemoryProperties;
        VkQueue m_vkQueue{VK_NULL_HANDLE};
        GlContext m_glContext{};
        // Pointers in the dispatcher must be initialized in initializeOpenGLDispatch().
        GlDispatch m_glDispatch;

        ComPtr<ID3D11Fence> m_d3d11Fence;
        ComPtr<ID3D12Fence> m_d3d12Fence;
        VkSemaphore m_vkTimelineSemaphore{VK_NULL_HANDLE};
        GLuint m_glSemaphore{0};
        UINT64 m_fenceValue{0};

        // Due to Vulkan semaphore transference rules(?) it looks like we may not be able to both signal and wait on an
        // imported semaphore. Use a separate fence for host-side flushes.
        VkFence m_vkFenceForFlush{VK_NULL_HANDLE};
        bool m_vkFlushPending{false};

        // Workaround: the AMD driver does not seem to like closing the handle for the shared fence when using
        // OpenGL. We keep it alive for the whole session.
        wil::shared_handle m_fenceHandleForAMDWorkaround;

        // Frame state.
        std::mutex m_frameMutex;
        std::condition_variable m_frameCondVar;
        uint64_t m_frameWaited{0};
        uint64_t m_frameBegun{0};
        uint64_t m_frameCompleted{0};
        uint64_t m_lastCpuFrameTimeUs{0};
        uint64_t m_lastGpuFrameTimeUs{0};
        ovrInputState m_cachedInputState{};
        std::vector<XrActionSet> m_activeActionSets;
        uint32_t m_actionSourcePriority[(xr::Side::Count + 1) * (size_t)ActionSourceIndex::Count]{};
        BodyTracking::BodyStateV2 m_cachedBodyState{};
        std::atomic<XrTime> m_lastPredictedDisplayTime{0};
        // Leaf lock: SDK/helper calls and other mutex acquisition stay outside it.
        mutable std::mutex m_trackingCacheMutex;
        XrTime m_lastRequestedViewDisplayTime{0};
        std::chrono::high_resolution_clock::time_point m_lastControllerSeenTime[xr::Side::Count]{};
        mutable std::optional<XrPosef> m_lastValidHmdPose;
        mutable XrSpaceLocationFlags m_lastValidHmdPoseFlags{};
        mutable std::optional<XrTime> m_lastValidHmdPoseTime;
        mutable std::optional<XrPosef> m_lastValidControllerPose[xr::Side::Count];
        mutable XrSpaceLocationFlags m_lastValidControllerPoseFlags[xr::Side::Count]{};
        mutable std::optional<XrView> m_lastValidViews;
        std::mt19937_64 m_viewJiggleRandom{0};
        std::optional<float> m_lastSeenIpd{};

        // DLSS-NR
        ComPtr<ID3D12Device> m_dlssnrDevice;
        bool m_dlssnrResourcesInitialized{};
        ComPtr<ID3D12Fence> m_dlssnrInFence;
        ComPtr<ID3D11Fence> m_dlssnrOutFence;
        std::unique_ptr<D3D12Utils::CommandContext> m_dlssnrContext;
        ovrSizei m_dlssnrFeatureResolution{0, 0};
        std::unique_ptr<nr_spatial::Pipeline> m_nrSpatialPipeline;
        std::unique_ptr<nr_spatial::Pipeline> m_nrNativePipeline;
        bool m_nrNativeNeedsDrain{};
        bool m_nrNativeNeedsFeatureReset{};
        int m_nrNativeStatus{};
        std::array<ovrSizei, 2> m_nrSpatialFeatureExtents{};
        std::array<ovrTextureSwapChain, 4> m_nrSpatialSourceChains{};
        bool m_nrSpatialFeatures{};
        bool m_nrSpatialNeedsDrain{};
        bool m_nrSpatialNeedsFeatureReset{};
        uint64_t m_nrSpatialLastFrame{UINT64_MAX};
        int m_nrSpatialStatus{};

        NVSDK_NGX_Handle* m_dlssnrFeature[xr::StereoView::Count]{nullptr, nullptr};
        decltype(&::NVSDK_NGX_D3D12_ReleaseFeature) m_dlssnrFeatureRelease[xr::StereoView::Count]{
            &::NVSDK_NGX_D3D12_ReleaseFeature, &::NVSDK_NGX_D3D12_ReleaseFeature};
        decltype(&::NVSDK_NGX_D3D12_EvaluateFeature) m_dlssnrFeatureEvaluate[xr::StereoView::Count]{
            &::NVSDK_NGX_D3D12_EvaluateFeature, &::NVSDK_NGX_D3D12_EvaluateFeature};
        ovrSizei m_dlssnrOutputSwapchainResolution{0, 0};
        ovrTextureFormat m_dlssnrOutputSwapchainFormat{OVR_FORMAT_UNKNOWN};
        ovrTextureSwapChain m_dlssnrOutputSwapchain{nullptr};
        std::vector<ComPtr<ID3D12Resource>> m_dlssnrOutputSwapchainImages;
        std::vector<ComPtr<ID3D11Texture2D>> m_dlssnrOutputSwapchainTextures;
        std::vector<ComPtr<ID3D11ShaderResourceView>> m_dlssnrOutputSwapchainSrvs;
        int m_dlssnrOutputSwapchainLastWrittenIndex{-1};
        NVSDK_NGX_Parameter* m_ngxParameters{nullptr};
        std::mutex m_dlssnrSettingsMutex;
        DlssnrSettings m_dlssnrSettings;
        bool m_dlssnrProfileValid{true};
        std::atomic<bool> m_usingBeforeSrNr{false};
        std::atomic<bool> m_hubrisFrameGeneration{false};
        bool m_observingBeforeSr{};

        // Statistics.
        double m_sessionStartTime{0.0};
        uint64_t m_sessionTotalFrameCount{0};
        std::deque<double> m_frameTimes;
        CpuTimer m_frameTimerApp;
        CpuTimer m_renderTimerApp;
        static constexpr uint32_t k_numGpuTimers = 3;
        std::unique_ptr<ITimer> m_gpuTimerApp[k_numGpuTimers];
        std::unique_ptr<ITimer> m_gpuTimerPrecomposition[k_numGpuTimers];
        std::array<bool, k_numGpuTimers> m_gpuTimerPrecompositionRecorded{};
        uint32_t m_currentTimerIndex{0};
        std::shared_ptr<SettingsWatcherState> m_settingsWatcherState;
    };

    // Singleton accessor.
    OpenXrApi* GetInstance();

    // A function to reset (delete) the singleton.
    void ResetInstance();

    extern std::filesystem::path dllHome;
    extern std::filesystem::path programData;

} // namespace virtualdesktop_openxr

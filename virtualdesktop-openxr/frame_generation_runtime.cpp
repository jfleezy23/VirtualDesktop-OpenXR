#include "pch.h"
#include "runtime.h"
#include "log.h"
#include "utils.h"
#include "frame_generation_layers.h"
#include "LastRoleWaitGuard.h"
#include "auto_fg_measurements.h"
#include "auto_fg_flow_observation.h"
#ifdef VDXR_AUTO_NR_NVAPI
#include "auto_fg_transition_boost.h"
#endif

#ifndef VDXR_PRIVATE_LAST_ROLE_WAIT_MODE
#define VDXR_PRIVATE_LAST_ROLE_WAIT_MODE 1
#endif
#ifndef VDXR_PRIVATE_KEEP_ORIGINAL_2X_WAIT
#define VDXR_PRIVATE_KEEP_ORIGINAL_2X_WAIT 0
#endif
static_assert(VDXR_PRIVATE_KEEP_ORIGINAL_2X_WAIT == 0);
static_assert(VDXR_PRIVATE_LAST_ROLE_WAIT_MODE == 1, "Release requires the C++ last-role wait guard");

namespace virtualdesktop_openxr {
    using namespace log;

    namespace {
        template <typename Settings>
        bool sameFrameGenerationSettings(const Settings& a, const Settings& b) {
            return a.enabled == b.enabled && a.style == b.style && a.intensity == b.intensity &&
                   a.localToneStrength == b.localToneStrength && a.localStructureStrength == b.localStructureStrength &&
                   a.skinStructureStrength == b.skinStructureStrength && a.foveationSize == b.foveationSize &&
                   a.processingResolution == b.processingResolution;
        }

        DXGI_FORMAT depthShaderFormat(DXGI_FORMAT format) {
            switch (format) {
            case DXGI_FORMAT_D16_UNORM:
            case DXGI_FORMAT_R16_TYPELESS:
                return DXGI_FORMAT_R16_UNORM;
            case DXGI_FORMAT_D24_UNORM_S8_UINT:
            case DXGI_FORMAT_R24G8_TYPELESS:
                return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            case DXGI_FORMAT_D32_FLOAT:
            case DXGI_FORMAT_R32_TYPELESS:
                return DXGI_FORMAT_R32_FLOAT;
            case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            case DXGI_FORMAT_R32G8X24_TYPELESS:
                return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            default:
                return DXGI_FORMAT_UNKNOWN;
            }
        }
    } // namespace

    bool OpenXrRuntime::makeEarlyFrameGenerationViews(const Space& layerSpace,
                                                      const Space& originSpace,
                                                      const XrCompositionLayerProjectionView (&appViews)[2],
                                                      const ovrLayerEyeFov& finalizedColour,
                                                      std::array<VDXRFG_ViewV1, 2>& result) noexcept {
        result = {};
        const auto fixed = [](const Space& space) {
            return space.action == XR_NULL_HANDLE &&
                   (space.referenceType == XR_REFERENCE_SPACE_TYPE_LOCAL ||
                    space.referenceType == XR_REFERENCE_SPACE_TYPE_STAGE ||
                    space.referenceType == XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT) &&
                   xr::math::Quaternion::IsNormalized(space.poseInSpace.orientation);
        };
        if (!fixed(layerSpace) || !fixed(originSpace))
            return false;
        // These reference-space conversions add only a live translation. The
        // late Pose pass still obtains that translation, IPD and depth metadata.
        // Standard/Depth Assist packing uses only this relative orientation.
        const auto layerPose =
            xr::math::Pose::Multiply(layerSpace.poseInSpace, xr::math::Pose::Invert(originSpace.poseInSpace));
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto& app = appViews[eye];
            const auto& rect = finalizedColour.Viewport[eye];
            if (!xr::math::Quaternion::IsNormalized(app.pose.orientation) || rect.Pos.x < 0 || rect.Pos.y < 0 ||
                rect.Size.w <= 0 || rect.Size.h <= 0)
                return false;
            const auto pose = xr::math::Pose::Multiply(app.pose, layerPose);
            auto& view = result[eye];
            view.position[0] = pose.position.x;
            view.position[1] = pose.position.y;
            view.position[2] = pose.position.z;
            view.orientation[0] = pose.orientation.x;
            view.orientation[1] = pose.orientation.y;
            view.orientation[2] = pose.orientation.z;
            view.orientation[3] = pose.orientation.w;
            // Preserve the late native-FOV round trip, including float storage.
            ovrFovPort fov{};
            fov.UpTan = tan(app.fov.angleUp);
            fov.DownTan = -tan(app.fov.angleDown);
            fov.LeftTan = -tan(app.fov.angleLeft);
            fov.RightTan = tan(app.fov.angleRight);
            view.fov[0] = -std::atan(fov.LeftTan);
            view.fov[1] = std::atan(fov.RightTan);
            view.fov[2] = std::atan(fov.UpTan);
            view.fov[3] = -std::atan(fov.DownTan);
            for (const auto component : view.position)
                if (!std::isfinite(component))
                    return false;
            for (const auto component : view.fov)
                if (!std::isfinite(component))
                    return false;
            if (view.fov[0] >= view.fov[1] || view.fov[3] >= view.fov[2])
                return false;
            view.rect = {static_cast<uint32_t>(rect.Pos.x),
                         static_cast<uint32_t>(rect.Pos.y),
                         static_cast<uint32_t>(rect.Size.w),
                         static_cast<uint32_t>(rect.Size.h)};
        }
        return true;
    }

    HRESULT OpenXrRuntime::prepareEarlyFrameGeneration(const XrFrameEndInfo& info,
                                                       FrameGenerationSourceLedger& ledger) {
        ledger = {};
        const auto& settings = m_precompositor.dlssnrSettings;
        if (m_fgBegunReservation.autoMode == 1 || !m_frameGeneration || !m_frameGeneration->initialized() ||
            m_frameGenerationBackend == 1 || m_frameGeneration->negotiatedDepthMode() == 2 ||
            !m_fgPreviousCapturedTime || m_fgNeedReprime.load() || !settings.enabled || settings.foveationSize < .90f ||
            m_frameGenerationUnavailable || !m_useAsyncSubmission || m_useApplicationDeviceForSubmission ||
            !m_d3d11Context || isD3D12Session() || isVulkanSession() || isOpenGLSession() ||
            !m_fgBegunReservation.valid || !m_fgBegunReservation.shouldRender ||
            info.displayTime != m_fgBegunReservation.currentTarget || info.layerCount != 1 || !info.layers ||
            !info.layers[0] || info.layers[0]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION ||
            m_layersForFrame.size() != 1 || !m_precompositor.finalColour[0] || !m_precompositor.finalColour[1] ||
            m_fgPreviousHistoryEpoch != m_fgBegunReservation.historyEpoch ||
            m_fgPreviousSpace != info.layers[0]->space ||
            m_fgPreviousSharpen != std::clamp(m_precompositor.sharpenFactor, 0.f, 1.f) ||
            !sameFrameGenerationSettings(settings, m_fgPreviousSettings) || m_fgColourEpoch == UINT64_MAX)
            return S_FALSE;
        // Preview on a copy because plan() records the current display period.
        // A real-only frame has no synthetic slot that could consume early flow.
        auto cadence = m_frameGenerationCadence;
        if (cadence.plan(m_fgBegunReservation, m_fgPreviousCapturedTime, true).count < 2)
            return S_FALSE;
        const auto& projection = *reinterpret_cast<const XrCompositionLayerProjection*>(info.layers[0]);
        if (projection.viewCount != 2 || !projection.views)
            return S_FALSE;
        FinalProjectionInput input;
        {
            std::shared_lock spacesLock(m_actionsAndSpacesMutex);
            if (!m_originSpace || !m_spaces.count(projection.space))
                return S_FALSE;
            const XrCompositionLayerProjectionView appViews[]{projection.views[0], projection.views[1]};
            if (!makeEarlyFrameGenerationViews(*reinterpret_cast<const Space*>(projection.space),
                                               *m_originSpace,
                                               appViews,
                                               m_layersForFrame[0].EyeFov,
                                               input.views))
                return S_FALSE;
        }
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto& source = *reinterpret_cast<const Swapchain*>(projection.views[eye].subImage.swapchain);
            const auto& before = m_fgPreviousFov[eye];
            const auto& fov = projection.views[eye].fov;
            if (source.xrDesc.createFlags &
                    (XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT | XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT) ||
                before.UpTan != static_cast<float>(tan(fov.angleUp)) ||
                before.DownTan != static_cast<float>(-tan(fov.angleDown)) ||
                before.LeftTan != static_cast<float>(-tan(fov.angleLeft)) ||
                before.RightTan != static_cast<float>(tan(fov.angleRight)) ||
                input.views[eye].rect.width != static_cast<uint32_t>(m_fgEyeResolution.w) ||
                input.views[eye].rect.height != static_cast<uint32_t>(m_fgEyeResolution.h))
                return S_FALSE;
            ledger.releasedViews[eye] = projection.views[eye].subImage;
            ledger.releasedIndices[eye] = source.lastReleasedIndex;
            ledger.colours[eye] = m_precompositor.finalColour[eye];
            ledger.colours[eye]->GetDesc(&ledger.descriptions[eye]);
            ledger.rects[eye] = input.views[eye].rect;
        }
        const auto& left = *reinterpret_cast<const Swapchain*>(projection.views[0].subImage.swapchain);
        const auto& right = *reinterpret_cast<const Swapchain*>(projection.views[1].subImage.swapchain);
        if (isSRGBFormat(left.dxgiFormatForSubmission) != isSRGBFormat(right.dxgiFormatForSubmission) ||
            m_fgFormat != (m_precompositor.isProj0SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM))
            return S_FALSE;
        // The swapchain mutex spans Colour, capacity and final Pose. Every
        // finalized production gets a new epoch even if its COM object repeats.
        ledger.epoch = ++m_fgColourEpoch;
        ledger.serial = input.serial = m_frameBegun;
        ledger.historyEpoch = m_fgBegunReservation.historyEpoch;
        ledger.owner = m_frameGeneration.get();
        ledger.space = projection.space;
        ledger.settings = settings;
        ledger.sharpen = m_precompositor.sharpenFactor;
        ledger.srgb = m_precompositor.isProj0SRGB;
        input.contentEpoch = ledger.epoch;
        input.colour = ledger.colours;
        input.time = info.displayTime;
        input.period = m_fgBegunReservation.period;
        input.nrEnabled = settings.enabled;
        const auto hr =
            m_frameGeneration->prepareFlow(input, m_liveStatus.available() ? &m_liveProducer.prepareResult : nullptr);
        if (hr == S_OK)
            ++m_liveProducer.prepares; // Validated, retained Prepare receipt.
        return hr;
    }

    bool OpenXrRuntime::frameGenerationSourcesMatch(const XrFrameEndInfo& info,
                                                    const FinalProjectionInput& input,
                                                    const FrameGenerationSourceLedger& ledger) const {
        if (!ledger.epoch || ledger.owner != m_frameGeneration.get() || ledger.serial != input.serial ||
            ledger.historyEpoch != m_fgBegunReservation.historyEpoch || info.layerCount != 1 || !info.layers ||
            !info.layers[0] || ledger.space != info.layers[0]->space || ledger.srgb != m_precompositor.isProj0SRGB ||
            ledger.sharpen != m_precompositor.sharpenFactor ||
            !sameFrameGenerationSettings(ledger.settings, m_precompositor.dlssnrSettings))
            return false;
        const auto& projection = *reinterpret_cast<const XrCompositionLayerProjection*>(info.layers[0]);
        if (projection.viewCount != 2 || !projection.views)
            return false;
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto& before = ledger.releasedViews[eye];
            const auto& after = projection.views[eye].subImage;
            const auto& a = ledger.rects[eye];
            const auto& b = input.views[eye].rect;
            if (before.swapchain != after.swapchain || before.imageArrayIndex != after.imageArrayIndex ||
                before.imageRect.offset.x != after.imageRect.offset.x ||
                before.imageRect.offset.y != after.imageRect.offset.y ||
                before.imageRect.extent.width != after.imageRect.extent.width ||
                before.imageRect.extent.height != after.imageRect.extent.height ||
                ledger.releasedIndices[eye] != reinterpret_cast<const Swapchain*>(after.swapchain)->lastReleasedIndex ||
                ledger.colours[eye] != input.colour[eye] || a.x != b.x || a.y != b.y || a.width != b.width ||
                a.height != b.height)
                return false;
            D3D11_TEXTURE2D_DESC actual{};
            input.colour[eye]->GetDesc(&actual);
            const auto& desc = ledger.descriptions[eye];
            if (desc.Width != actual.Width || desc.Height != actual.Height || desc.Format != actual.Format ||
                desc.MipLevels != actual.MipLevels || desc.ArraySize != actual.ArraySize ||
                desc.SampleDesc.Count != actual.SampleDesc.Count ||
                desc.SampleDesc.Quality != actual.SampleDesc.Quality)
                return false;
        }
        return true;
    }

    bool OpenXrRuntime::prepareFrameGeneration(const XrFrameEndInfo& info, const FrameGenerationSourceLedger* ledger) {
        CHECK_MSG(!m_fgDepthCompletionUnknown, "FG depth completion unknown; refusing new captures");
        CHECK_MSG(!m_fgTransactionForFrame.ticket.token, "Unpublished FG transaction; refusing new captures");
        m_fgDepthSnapshotForFrame = false;
        const auto& settings = m_precompositor.dlssnrSettings;
        using Route = live_status::Route;
        const auto bypass = [&](bool temporary = false, Route reason = Route::ineligible) {
            m_liveProducer.route = m_frameGenerationUnavailable ? Route::unavailable : reason;
            // Live history pressure must not shorten the next recovery prime.
            m_fgDesiredMultiplier = temporary ? m_frameGenerationMode : 1;
            m_fgPreviousCapturedTime = 0;
            m_frameGenerationCadence.reset();
            if (m_frameGeneration && m_frameGeneration->initialized()) {
                const auto result = m_frameGeneration->reset(0);
                if (result != VDXRFG_E_BUSY) {
                    CHECK_HRCMD(result);
                }
            }
            return false;
        };
        if (m_fgBegunReservation.autoMode == 1) {
            // Native groups use ordinary projection delivery and retain the independent NR route.
            // A later synthetic group must prime from fresh input.
            m_liveProducer.route = Route::off;
            m_fgPreviousCapturedTime = 0;
            m_fgDesiredMultiplier = 1;
            return false;
        }
        const bool expiredRecovery = VDXR_PRIVATE_2X_RECOVERY && m_fgBegunReservation.multiplier == 2 &&
                                     m_fgBegunReservation.reason == PredictionReservationReason::expired2 &&
                                     !m_fgBegunReservation.valid && m_fgBegunReservation.shouldRender &&
                                     info.displayTime == m_fgBegunReservation.returnedDisplayTime;
        // D3D12 resolves the quad after capacity. The worker queues its ordinary native copy
        // before opening capacity, so the next resolve can order itself after that read.
        const bool allowQuad = info.layerCount == 2 && m_deliveryTransport && isD3D12Session() && m_d3d12CommandQueue &&
                               !settings.enabled && m_hubrisFrameGeneration.load(std::memory_order_acquire);
        const bool eligible =
            m_frameGenerationMode && !m_frameGenerationUnavailable && m_useAsyncSubmission &&
            !m_useApplicationDeviceForSubmission && (!settings.enabled || settings.foveationSize >= .90f) &&
            (settings.enabled || m_d3d11Context || m_d3d12CommandQueue) &&
            frameGenerationLayerLayoutSupported(info, m_layersForFrame, allowQuad) && m_precompositor.finalColour[0] &&
            m_precompositor.finalColour[1] && m_fgBegunReservation.shouldRender &&
            ((m_fgBegunReservation.valid && info.displayTime == m_fgBegunReservation.currentTarget) || expiredRecovery);
        if (!eligible) {
            return bypass();
        }
        const auto& sourceProjection = *reinterpret_cast<const XrCompositionLayerProjection*>(info.layers[0]);
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto& view = sourceProjection.views[eye];
            const auto& source = *reinterpret_cast<const Swapchain*>(view.subImage.swapchain);
            if (source.xrDesc.createFlags &
                (XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT | XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT)) {
                return bypass();
            }
        }
        const auto& leftSource = *reinterpret_cast<const Swapchain*>(sourceProjection.views[0].subImage.swapchain);
        const auto& rightSource = *reinterpret_cast<const Swapchain*>(sourceProjection.views[1].subImage.swapchain);
        if (isSRGBFormat(leftSource.dxgiFormatForSubmission) != isSRGBFormat(rightSource.dxgiFormatForSubmission)) {
            return bypass();
        }
        const bool reprime = !expiredRecovery && m_fgNeedReprime.exchange(false);
        if (reprime) {
            m_fgPreviousCapturedTime = 0;
        }
        const auto& projection = m_layersForFrame[0].EyeFov;
        const bool hasDepth = projection.Header.Type == ovrLayerType_EyeFovDepth;
        const auto size = projection.Viewport[0].Size;
        if (size.w <= 0 || size.h <= 0 || projection.Viewport[1].Size.w != size.w ||
            projection.Viewport[1].Size.h != size.h) {
            return bypass();
        }
        if (hasDepth) {
            // Depth sources remain app-owned even when NR owns the colour.
            // Preserve the old complete fallback for APIs whose return-queue
            // protection is not implemented by protectFrameGenerationSources.
            if (!m_d3d11Context && !m_d3d12CommandQueue)
                return bypass();
            const auto& depthProjection = m_layersForFrame[0].EyeFovDepth.ProjectionDesc;
            if (!std::isfinite(depthProjection.Projection22) || !std::isfinite(depthProjection.Projection23) ||
                !std::isfinite(depthProjection.Projection32) || !depthProjection.Projection23 ||
                !depthProjection.Projection32)
                return bypass();
            for (unsigned eye = 0; eye < 2; ++eye) {
                const auto& image = m_precompositor.finalDepth[eye];
                const auto& rect = projection.Viewport[eye];
                if (!image || !m_layersForFrame[0].EyeFovDepth.DepthTexture[eye] || rect.Pos.x < 0 || rect.Pos.y < 0)
                    return bypass();
                D3D11_TEXTURE2D_DESC desc{};
                image->GetDesc(&desc);
                ComPtr<ID3D11Device> owner;
                image->GetDevice(&owner);
                ComPtr<IUnknown> sourceIdentity, submissionIdentity;
                if (FAILED(owner.As(&sourceIdentity)) || FAILED(m_ovrSubmissionDevice.As(&submissionIdentity)) ||
                    sourceIdentity.Get() != submissionIdentity.Get() || desc.SampleDesc.Count != 1 || !desc.ArraySize ||
                    depthShaderFormat(desc.Format) == DXGI_FORMAT_UNKNOWN ||
                    uint64_t(rect.Pos.x) + rect.Size.w > desc.Width || uint64_t(rect.Pos.y) + rect.Size.h > desc.Height)
                    return bypass();
                auto entry = reinterpret_cast<const XrBaseInStructure*>(sourceProjection.views[eye].next);
                while (entry && entry->type != XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR)
                    entry = entry->next;
                if (!entry)
                    return bypass();
                const auto& depth = *reinterpret_cast<const XrCompositionLayerDepthInfoKHR*>(entry);
                const auto& source = *reinterpret_cast<const Swapchain*>(depth.subImage.swapchain);
                if (source.xrDesc.createFlags &
                    (XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT | XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT))
                    return bypass();
            }
        }
        D3D11_TEXTURE2D_DESC texture{};
        m_precompositor.finalColour[0]->GetDesc(&texture);
        DXGI_FORMAT format = m_precompositor.isProj0SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        if (texture.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && texture.Format != format &&
            texture.Format != DXGI_FORMAT_R8G8B8A8_UNORM && texture.Format != DXGI_FORMAT_B8G8R8A8_TYPELESS &&
            texture.Format != DXGI_FORMAT_B8G8R8A8_UNORM && texture.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
            return bypass();
        }
        // Validate the actual final rays and original source pair before
        // requesting any persistent guide memory. This value copy also keeps
        // caller-owned OpenXR next chains out of backend state.
        FinalProjectionInput input;
        input.colour = m_precompositor.finalColour;
        input.depth = m_precompositor.originalFgDepth;
        input.serial = m_frameBegun;
        input.nrEnabled = settings.enabled;
        input.entry = vdxrfg::pair_capture::currentEntry;
        input.time = info.displayTime;
        input.period = m_fgBegunReservation.period;
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto& pose = projection.RenderPose[eye];
            auto& view = input.views[eye];
            view.position[0] = pose.Position.x;
            view.position[1] = pose.Position.y;
            view.position[2] = pose.Position.z;
            view.orientation[0] = pose.Orientation.x;
            view.orientation[1] = pose.Orientation.y;
            view.orientation[2] = pose.Orientation.z;
            view.orientation[3] = pose.Orientation.w;
            view.fov[0] = -std::atan(projection.Fov[eye].LeftTan);
            view.fov[1] = std::atan(projection.Fov[eye].RightTan);
            view.fov[2] = std::atan(projection.Fov[eye].UpTan);
            view.fov[3] = -std::atan(projection.Fov[eye].DownTan);
            const auto& rect = projection.Viewport[eye];
            if (rect.Pos.x < 0 || rect.Pos.y < 0)
                return bypass();
            view.rect = {static_cast<uint32_t>(rect.Pos.x),
                         static_cast<uint32_t>(rect.Pos.y),
                         static_cast<uint32_t>(rect.Size.w),
                         static_cast<uint32_t>(rect.Size.h)};
            auto& guide = input.depth[eye];
            // Sharpen-only dispatches can pad an unaligned viewport rather
            // than resize it. Do not describe that padding as an affine map.
            if (std::abs(m_upscalingMultiplier - 1.f) <= FLT_EPSILON &&
                (view.rect.width != guide.colourRect.width || view.rect.height != guide.colourRect.height))
                guide.affineVerified = false;
            for (unsigned axis = 0; axis < 3; ++axis)
                if (!std::isfinite(view.position[axis]) || !std::isfinite(guide.captureView.position[axis]) ||
                    std::abs(view.position[axis] - guide.captureView.position[axis]) > 1e-5f)
                    guide.affineVerified = false;
            float norm{};
            for (unsigned axis = 0; axis < 4; ++axis) {
                if (!std::isfinite(view.orientation[axis]) || !std::isfinite(guide.captureView.orientation[axis]) ||
                    !std::isfinite(view.fov[axis]) || !std::isfinite(guide.captureView.fov[axis]) ||
                    std::abs(view.orientation[axis] - guide.captureView.orientation[axis]) > 1e-5f ||
                    std::abs(view.fov[axis] - guide.captureView.fov[axis]) > 1e-5f)
                    guide.affineVerified = false;
                norm += view.orientation[axis] * view.orientation[axis];
            }
            if (!std::isfinite(norm) || std::abs(norm - 1.f) > .02f || view.fov[0] >= view.fov[1] ||
                view.fov[3] >= view.fov[2])
                guide.affineVerified = false;
        }
        if (expiredRecovery) {
            // Timing-only recovery never initializes/captures a GPU ticket.
            // Apply capture's colour/view admission checks before preserving
            // future 2x cadence. Unsupported input still takes ordinary bypass.
            ComPtr<IUnknown> expectedDevice;
            if (!m_ovrSubmissionDevice || FAILED(m_ovrSubmissionDevice.As(&expectedDevice)))
                return bypass();
            for (unsigned eye = 0; eye < 2; ++eye) {
                const auto& view = input.views[eye];
                const auto& rect = view.rect;
                D3D11_TEXTURE2D_DESC desc{};
                ComPtr<ID3D11Device> owner;
                ComPtr<IUnknown> identity;
                input.colour[eye]->GetDevice(&owner);
                input.colour[eye]->GetDesc(&desc);
                const bool bgra = desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                                  desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                  desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
                if (!owner || FAILED(owner.As(&identity)) || identity.Get() != expectedDevice.Get() ||
                    desc.SampleDesc.Count != 1 || !desc.ArraySize || !rect.width || !rect.height ||
                    rect.width != static_cast<unsigned>(size.w) || rect.height != static_cast<unsigned>(size.h) ||
                    uint64_t(rect.x) + rect.width > desc.Width || uint64_t(rect.y) + rect.height > desc.Height ||
                    (!bgra && desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && desc.Format != format &&
                     desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM))
                    return bypass();
                float norm{};
                for (const auto component : view.orientation) {
                    if (!std::isfinite(component))
                        return bypass();
                    norm += component * component;
                }
                if (std::abs(norm - 1.f) > .02f)
                    return bypass();
                for (const auto component : view.position)
                    if (!std::isfinite(component))
                        return bypass();
                for (const auto component : view.fov)
                    if (!std::isfinite(component))
                        return bypass();
                if (view.fov[0] >= view.fov[1] || view.fov[3] >= view.fov[2])
                    return bypass();
            }
            return bypass(true, Route::reprime);
        }
        if (!m_fgDepthGuidanceRequested && m_frameGenerationDepthMode != 0 && m_frameGenerationBackend != 1 &&
            frameGenerationDepthSourceValid(m_ovrSubmissionDevice.Get(), input.depth[0]) &&
            frameGenerationDepthSourceValid(m_ovrSubmissionDevice.Get(), input.depth[1])) {
            // A session upgrades at most once. Gaps, resize and unsupported
            // modules retain this request so they cannot cause recreate loops.
            m_fgDepthGuidanceRequested = true;
        }
        const bool guideUpgrade =
            m_frameGeneration && m_fgDepthGuidanceRequested && !m_frameGeneration->depthGuidanceRequested();
        // The generated input is always the first projection. VDXR's
        // existing first-layer policy ignores source alpha, even when an XR
        // bridge sets BLEND_TEXTURE_SOURCE_ALPHA. Describe the finalized
        // projection sent to VD, rather than those unused application flags.
        constexpr bool opaqueInput = true;
        if (m_frameGeneration) {
            const auto opacityResult = m_frameGeneration->updateOpaqueInput(opaqueInput);
            if (opacityResult == VDXRFG_E_BUSY)
                return bypass(true, Route::busy);
            CHECK_HRCMD(opacityResult);
            if (opacityResult == S_OK)
                m_fgPreviousCapturedTime = 0;
        }
        if (m_frameGeneration &&
            (m_fgEyeResolution.w != size.w || m_fgEyeResolution.h != size.h || m_fgFormat != format || guideUpgrade)) {
            // An active group owns these output banks. Publish this input on
            // the legacy path, which makes the following producer await drain.
            std::unique_lock lock(m_asyncSubmissionMutex);
            if (m_fgActiveSubmission) {
                return bypass(guideUpgrade, Route::busy);
            }
            lock.unlock();
            // Alignment has already queued reads for this frame. Keep its
            // sources through backend teardown for real-B capture or the
            // complete-layer fallback and its application return-queue fence.
            const auto finalDepthForFrame = m_precompositor.finalDepth;
            const auto originalDepthForFrame = m_precompositor.originalFgDepth;
            cleanupFrameGeneration();
            m_precompositor.finalDepth = finalDepthForFrame;
            m_precompositor.originalFgDepth = originalDepthForFrame;
            m_fgPreviousCapturedTime = 0;
            // An upgrade reparses a fresh input next frame. Ordinary resize
            // keeps the existing same-frame recreation path and owned sources.
            if (guideUpgrade)
                return bypass(true, Route::reprime);
        }
        if (!m_frameGeneration) {
            // Each synthetic role has its own chain, shared across ticket banks:
            // the worker retires a group before preparing the next. Real B stays
            // banked because the producer can precopy it while a group is active.
            const auto finalDepthForFrame = m_precompositor.finalDepth;
            const auto originalDepthForFrame = m_precompositor.originalFgDepth;
            auto rollback = MakeScopeGuard([&] {
                cleanupFrameGeneration();
                m_precompositor.finalDepth = finalDepthForFrame;
                m_precompositor.originalFgDepth = originalDepthForFrame;
            });
            const auto capacity = m_autoFgEnabled ? m_autoFgMaxMode.load() : m_frameGenerationMode;
            // Only an initial, unsubmitted allocation may be retried. The existing
            // rollback tears down partial resources before the next app frame.
            const auto trySmallerCapacity = [&](bool outOfMemory) {
                // Preserve the existing 4x surface fallback. Below 3x, retry only
                // for known memory pressure, and never retry below the 2x FG layout.
                if (!m_autoFgEnabled || capacity <= 2 || (capacity == 3 && !outOfMemory))
                    return false;
                m_autoFgMaxMode = capacity - 1;
                m_autoFgNextMode = capacity - 1;
                Log("Auto FG will retry at %ux capacity.\n", capacity - 1);
                return true;
            };
            bool allocatingSurfaces{};
            ovrResult surfaceResult = ovrSuccess;
            try {
                ComPtr<IDXGIDevice> device;
                CHECK_HRCMD(m_ovrSubmissionDevice.As(&device));
                ComPtr<IDXGIAdapter> adapter;
                CHECK_HRCMD(device->GetAdapter(&adapter));
                CHECK_HRCMD(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_fgDevice)));
                allocatingSurfaces = true;
                for (unsigned bankIndex = 0; bankIndex < m_fgPresentationBanks.size(); ++bankIndex) {
                    auto& bank = m_fgPresentationBanks[bankIndex];
                    for (unsigned role = 0; role < bank.size(); ++role) {
                        if ((bankIndex && role != static_cast<unsigned>(FrameGenerationRole::real)) ||
                            (role == 1 && capacity == 2) || (role == 3 && capacity != 4)) {
                            continue;
                        }
                        auto& slice = bank[role];
                        ovrTextureSwapChainDesc desc{};
                        desc.Type = ovrTexture_2D;
                        desc.ArraySize = desc.MipLevels = desc.SampleCount = 1;
                        desc.Width = 2 * size.w;
                        desc.Height = size.h;
                        desc.Format =
                            m_precompositor.isProj0SRGB ? OVR_FORMAT_R8G8B8A8_UNORM_SRGB : OVR_FORMAT_R8G8B8A8_UNORM;
                        desc.MiscFlags = ovrTextureMisc_DX_Typeless;
                        CHECK_OVRCMD(surfaceResult = createSubmissionSwapchain(
                                         m_ovrSession, presentationDevice(), &desc, &slice.ovrSwapchain, true));
                        int count{};
                        CHECK_OVRCMD(surfaceResult =
                                         submissionSwapchainLength(m_ovrSession, slice.ovrSwapchain, &count));
                        CHECK_MSG(count > 0, "Empty frame-generation presentation chain");
                        for (int index = 0; index < count; ++index) {
                            ComPtr<ID3D11Texture2D> image;
                            CHECK_OVRCMD(surfaceResult = submissionSwapchainBuffer(
                                             m_ovrSession, slice.ovrSwapchain, index, IID_PPV_ARGS(&image)));
                            slice.images.push_back(std::move(image));
                        }
                        slice.resolution = {desc.Width, desc.Height};
                    }
                }
            } catch (const std::exception& error) {
                // No FG input was submitted. The active rollback owns every
                // partial chain; the complete NR layer remains available.
                if (allocatingSurfaces && m_fgDevice && SUCCEEDED(m_fgDevice->GetDeviceRemovedReason()) &&
                    trySmallerCapacity(surfaceResult == ovrError_MemoryAllocationFailure))
                    return bypass(true, Route::reprime);
                m_frameGenerationUnavailable = true;
                ErrorLog("Frame-generation presentation allocation failed: %s; preserving NR.\n", error.what());
                return bypass();
            }
            // Route by the requested session mode. Depth Assist may start without
            // guides or drop back to the color API and must keep its original DLL.
            auto modulePath = std::filesystem::absolute(dllHome / L"vdxr-frame-generation.dll");
            if (m_autoFgEnabled) {
                // Only this module supports changing the number of slots within a session.
                modulePath = modulePath.parent_path() / L"vdxr-frame-generation-auto.dll";
            } else if (m_frameGenerationDepthMode == 0 && m_frameGenerationBackend == 0) {
                const auto standard = modulePath.parent_path() / L"vdxr-frame-generation-standard.dll";
                std::error_code ec;
                if (std::filesystem::is_regular_file(standard, ec)) {
                    modulePath = standard;
                } else {
                    ErrorLog("Standard FG module unavailable, using the original module (error %d).\n", ec.value());
                }
            }
            m_frameGeneration = std::make_unique<FrameGeneration>();
            FrameGeneration::InitInfo init{m_ovrSubmissionDevice.Get(),
                                           m_ovrSubmissionContext.Get(),
                                           m_fgDevice.Get(),
                                           modulePath,
                                           static_cast<uint32_t>(size.w),
                                           static_cast<uint32_t>(size.h),
                                           capacity,
                                           format};
            // The runtime does not consume module GPU statistics. Dedicated
            // offscreen benchmarks request their own timing-enabled contexts.
            init.deliveryDevice11 = m_deliveryTransport ? presentationDevice() : nullptr;
            init.deliveryContext11 = m_deliveryTransport ? presentationContext() : nullptr;
            init.variableCadence = m_autoFgEnabled;
            init.enableGpuTiming = false;
            init.useFidelityFxFull = m_frameGenerationBackend == 1;
            init.nvidiaFlowPreset = m_frameGenerationNvidiaFlowPreset;
            init.enableDepthGuidance = m_fgDepthGuidanceRequested;
            init.opaqueInput = opaqueInput;
            init.depthMode = m_frameGenerationDepthMode;
            const auto result = m_frameGeneration->initialize(init);
            if (FAILED(result)) {
                if (result == VDXRFG_E_POISONED) {
                    rollback.Deactivate();
                    CHECK_HRCMD(result);
                }
                if (result == E_OUTOFMEMORY && trySmallerCapacity(true))
                    return bypass(true, Route::reprime);
                m_frameGenerationUnavailable = true;
                ErrorLog("Frame generation unavailable (backend %s, 0x%08x); preserving the real-frame path.\n",
                         init.useFidelityFxFull ? "FidelityFX full" : "NVIDIA",
                         static_cast<unsigned>(result));
                return bypass();
            }
            if (m_frameGenerationDepthMode == 2 && m_frameGeneration->negotiatedDepthMode() != 2 &&
                !m_fgDepthModeFallbackWarned) {
                m_fgDepthModeFallbackWarned = true;
                ErrorLog("Depth reconstruction requested; using Standard FG until compatible NVIDIA V5 support "
                         "and usable game depth are available.\n");
            }
            if (!init.useFidelityFxFull) {
                TraceLoggingWrite(g_traceProvider,
                                  "FrameGenerationNvidiaFlowPreset",
                                  TLArg(init.nvidiaFlowPreset, "Requested"),
                                  TLArg(m_frameGeneration->negotiatedNvidiaFlowPreset(), "Effective"));
            }
            m_fgEyeResolution = size;
            m_fgFormat = format;
            rollback.Deactivate();
        }
        const auto& previous = m_fgPreviousSettings;
        const auto sharpen = std::clamp(m_precompositor.sharpenFactor, 0.f, 1.f);
        bool changedFov{};
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto& before = m_fgPreviousFov[eye];
            const auto& after = projection.Fov[eye];
            changedFov |= before.UpTan != after.UpTan || before.DownTan != after.DownTan ||
                          before.LeftTan != after.LeftTan || before.RightTan != after.RightTan;
        }
        if (m_fgPreviousCapturedTime &&
            (m_fgPreviousHistoryEpoch != m_fgBegunReservation.historyEpoch ||
             m_fgPreviousSpace != info.layers[0]->space || changedFov || m_fgPreviousSharpen != sharpen ||
             settings.enabled != previous.enabled || settings.style != previous.style ||
             settings.intensity != previous.intensity || settings.localToneStrength != previous.localToneStrength ||
             settings.localStructureStrength != previous.localStructureStrength ||
             settings.skinStructureStrength != previous.skinStructureStrength ||
             settings.foveationSize != previous.foveationSize ||
             settings.processingResolution != previous.processingResolution)) {
            const auto result = m_frameGeneration->reset(1);
            if (result == VDXRFG_E_BUSY) {
                return bypass(true, Route::busy);
            }
            CHECK_HRCMD(result);
            m_fgPreviousCapturedTime = 0;
        }
        input.slots = m_frameGenerationCadence.plan(
            m_fgBegunReservation, m_fgPreviousCapturedTime, m_fgPreviousCapturedTime != 0);
        if (ledger && frameGenerationSourcesMatch(info, input, *ledger))
            input.contentEpoch = ledger->epoch;
        const bool traceCapture = IsTraceEnabled();
        input.observeAutoDeadline = m_autoFgEnabled && traceCapture;
        const bool collectDepthDiagnostics = traceCapture || m_liveStatus.available();
        FrameGeneration::CaptureDiagnostics depthDiagnostics{};
        const auto result = m_frameGeneration->capture(
            input, m_fgTransactionForFrame, collectDepthDiagnostics ? &depthDiagnostics : nullptr);
        TraceLoggingWrite(
            log::g_traceProvider,
            "FG_Capture",
            TLArg(input.serial, "Serial"),
            TLArg(m_fgBegunReservation.autoMode ? m_fgBegunReservation.autoMode : m_frameGenerationMode,
                  "RequestedMultiplier"),
            TLArg(m_fgBegunReservation.multiplier, "ReservedMultiplier"),
            TLArg(input.slots.count, "Slots"),
            TLArg(input.time, "Target"),
            TLArg(m_fgPreviousCapturedTime, "PreviousTarget"),
            TLArg(static_cast<int>(result), "Result"),
            TLArg(collectDepthDiagnostics, "DepthDiagnosticsCollected"),
            TLArg(depthDiagnostics.apiVersion, "SubmitEnvelopeVersion"),
            TLArg(depthDiagnostics.submitCalled, "ApiSubmitCalled"),
            TLArg(static_cast<int>(depthDiagnostics.submitResult), "ApiSubmitResult"),
            TLArg(depthDiagnostics.preparedUsed, "PreparedFlowUsed"),
            TLArg(static_cast<int>(depthDiagnostics.preparedResult), "PreparedFlowResult"),
            TLArg(depthDiagnostics.guideMask, "GuideMask"),
            TLArg(depthDiagnostics.guideSerial, "GuideSerial"),
            TLArg(depthDiagnostics.guideEpoch, "GuideEpoch"),
            TLArg(depthDiagnostics.guideEncoding, "GuideEncoding"),
            TLArg(depthDiagnostics.previousSerial, "ReturnedPreviousSerial"),
            TLArg(depthDiagnostics.currentSerial, "ReturnedCurrentSerial"),
            TLArg(depthDiagnostics.ticketToken, "ReturnedTicketToken"),
            TLArg(m_frameGeneration->depthGuidanceEnabled(), "DepthContextAvailable"),
            TLArg(m_frameGeneration->depthGuidanceRequested(), "DepthRequested"),
            TLArg(m_frameGenerationBackend, "Backend"),
            TLArg(m_frameGenerationDepthMode, "RequestedDepthMode"),
            TLArg(m_frameGeneration->negotiatedDepthMode(), "NegotiatedDepthMode"),
            TLArg((input.depth[0].affineVerified ? 1u : 0u) | (input.depth[1].affineVerified ? 2u : 0u),
                  "DepthAffineMask"),
            TLArg((frameGenerationDepthSourceValid(m_ovrSubmissionDevice.Get(), input.depth[0]) ? 1u : 0u) |
                      (frameGenerationDepthSourceValid(m_ovrSubmissionDevice.Get(), input.depth[1]) ? 2u : 0u),
                  "DepthSourceValidMask"));
        m_liveProducer.captureResult = static_cast<uint32_t>(result);
        m_liveProducer.consumes += depthDiagnostics.preparedUsed;
        // Only the actual accepted submit envelope can provide a guide.
        if (depthDiagnostics.submitCalled && depthDiagnostics.submitResult == S_OK)
            m_liveProducer.guides = depthDiagnostics.guideMask;
        if (result == VDXRFG_E_BUSY || result == VDXRFG_E_REJECTED) {
            return bypass(result == VDXRFG_E_BUSY, result == VDXRFG_E_BUSY ? Route::busy : Route::ineligible);
        }
        CHECK_HRCMD(result);
        if (hasDepth) {
            snapshotFrameGenerationDepth(m_fgTransactionForFrame, m_layersForFrame[0].EyeFovDepth);
            if (m_deliveryTransport) {
                auto& depth = m_fgDepthPresentationBanks[m_fgTransactionForFrame.ticket.bank];
                CHECK_OVRCMD(commitSubmissionSwapchain(m_ovrSession, depth.output.ovrSwapchain));
                m_fgDepthDelivery[m_fgTransactionForFrame.ticket.bank] = m_deliveryTransport->prepare(
                    {depth.output.ovrSwapchain}, m_fgTransactionForFrame.ticket.current_serial);
                // The producer snapshot now has a bank-owned GPU-ready receipt.
                // P consumes it before B's signal; failed P work retains both
                // transport and transaction and stops subsequent publication.
                m_fgDepthCompletionUnknown = false;
            }
        }
        if (!m_deliveryTransport && (!settings.enabled || hasDepth)) {
            // Ordinary sources can alias the application's swapchain. Queue B
            // into its private presentation image before xrEndFrame returns,
            // while the producer still owns this context. The worker reuses
            // this exact prepared copy rather than rereading reused app pixels.
            // For depth groups this signal also covers the preceding snapshot,
            // including NR sessions: the real color/depth pair is one consumer.
            auto& real = m_fgPresentationBanks[m_fgTransactionForFrame.ticket.bank][2];
            int image{};
            CHECK_OVRCMD(submissionSwapchainIndex(m_ovrSession, real.ovrSwapchain, &image));
            CHECK_MSG(image >= 0 && static_cast<size_t>(image) < real.images.size(), "Invalid FG real-frame image");
            CHECK_HRCMD(m_frameGeneration->copyOutput(
                m_fgTransactionForFrame, FrameGenerationRole::real, real.images[image].Get()));
            // The real role's successfully queued signal now owns every depth
            // read/write before it. Failure above deliberately keeps the graph.
            if (hasDepth)
                m_fgDepthCompletionUnknown = false;
        }
        m_fgPreviousCapturedTime = input.time;
        m_fgPreviousHistoryEpoch = m_fgBegunReservation.historyEpoch;
        m_fgPreviousSpace = info.layers[0]->space;
        m_fgPreviousSharpen = sharpen;
        for (unsigned eye = 0; eye < 2; ++eye) {
            m_fgPreviousFov[eye] = projection.Fov[eye];
        }
        m_fgPreviousSettings = settings;
        m_fgDesiredMultiplier = m_frameGenerationMode;
        m_liveProducer.route = reprime                                ? Route::reprime
                               : m_fgTransactionForFrame.ticket.prime ? Route::priming
                                                                      : Route::ordinary;
        return true;
    }

    void OpenXrRuntime::snapshotFrameGenerationDepth(OwnedFrameTransaction& transaction,
                                                     const ovrLayerEyeFovDepth& layer) {
        CHECK_MSG(transaction.ticket.bank < m_fgDepthPresentationBanks.size(), "Invalid FG depth bank");
        auto& bank = m_fgDepthPresentationBanks[transaction.ticket.bank];
        // Submit cannot hand out this bank until its preceding ticket retires.
        // Retain sources and caches even if allocation, copy or signaling fails.
        if (m_deliveryTransport)
            m_fgDepthDelivery[transaction.ticket.bank] = {};
        bank.token = transaction.ticket.token;
        bank.sources = m_precompositor.finalDepth;
        if (!bank.output.ovrSwapchain) {
            ovrTextureSwapChainDesc desc{};
            desc.Type = ovrTexture_2D;
            desc.Format = OVR_FORMAT_D32_FLOAT;
            desc.Width = 2 * m_fgEyeResolution.w;
            desc.Height = m_fgEyeResolution.h;
            desc.ArraySize = desc.MipLevels = desc.SampleCount = 1;
            desc.BindFlags = ovrTextureBind_DX_DepthStencil;
            desc.MiscFlags = ovrTextureMisc_DX_Typeless;
            CHECK_OVRCMD(m_deliveryTransport
                             ? m_deliveryTransport->createFrameGenerationDepth(desc, &bank.output.ovrSwapchain)
                             : createSubmissionSwapchain(
                                   m_ovrSession, m_ovrSubmissionDevice.Get(), &desc, &bank.output.ovrSwapchain));
            int count{};
            CHECK_OVRCMD(submissionSwapchainLength(m_ovrSession, bank.output.ovrSwapchain, &count));
            CHECK_MSG(count > 0, "Empty FG depth presentation chain");
            for (int index = 0; index < count; ++index) {
                ComPtr<ID3D11Texture2D> image;
                CHECK_OVRCMD(
                    submissionSwapchainBuffer(m_ovrSession, bank.output.ovrSwapchain, index, IID_PPV_ARGS(&image)));
                D3D11_DEPTH_STENCIL_VIEW_DESC view{};
                view.Format = DXGI_FORMAT_D32_FLOAT;
                view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                ComPtr<ID3D11DepthStencilView> dsv;
                CHECK_HRCMD(m_ovrSubmissionDevice->CreateDepthStencilView(image.Get(), &view, &dsv));
                bank.output.images.push_back(std::move(image));
                bank.output.dsvs.push_back(std::move(dsv));
            }
        }
        CHECK_OVRCMD(m_deliveryTransport
                         ? m_deliveryTransport->acquireFrameGenerationDepthForWrite(bank.output.ovrSwapchain,
                                                                                    &bank.preparedImage)
                         : submissionSwapchainIndex(m_ovrSession, bank.output.ovrSwapchain, &bank.preparedImage));
        CHECK_MSG(bank.preparedImage >= 0 && static_cast<size_t>(bank.preparedImage) < bank.output.dsvs.size(),
                  "Invalid FG depth presentation image");
        for (unsigned eye = 0; eye < 2; ++eye) {
            D3D11_TEXTURE2D_DESC desc{}, existing{};
            bank.sources[eye]->GetDesc(&desc);
            const auto srvFormat = depthShaderFormat(desc.Format);
            desc.Format = utils::getTypelessFormat(desc.Format);
            desc.MipLevels = desc.ArraySize = 1;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = desc.CPUAccessFlags = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            if (bank.inputCopies[eye])
                bank.inputCopies[eye]->GetDesc(&existing);
            if (!bank.inputCopies[eye] || existing.Width != desc.Width || existing.Height != desc.Height ||
                existing.Format != desc.Format) {
                ComPtr<ID3D11Texture2D> image;
                CHECK_HRCMD(m_ovrSubmissionDevice->CreateTexture2D(&desc, nullptr, &image));
                D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format = srvFormat;
                view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D.MipLevels = 1;
                ComPtr<ID3D11ShaderResourceView> srv;
                CHECK_HRCMD(m_ovrSubmissionDevice->CreateShaderResourceView(image.Get(), &view, &srv));
                bank.inputCopies[eye] = std::move(image);
                bank.srvs[eye] = std::move(srv);
            }
        }
        if (m_d3d11Device == m_ovrSubmissionDevice && !m_d3d11ContextState) {
            m_ovrSubmissionContext->SwapDeviceContextState(m_ovrSubmissionContextState.Get(),
                                                           m_d3d11ContextState.ReleaseAndGetAddressOf());
        }
        m_fgDepthSnapshotForFrame = true;
        m_fgDepthCompletionUnknown = true;
        for (unsigned eye = 0; eye < 2; ++eye) {
            // Depth/stencil copies must cover the entire subresource. The
            // shader then point-maps the established final-color viewport.
            m_ovrSubmissionContext->CopySubresourceRegion(
                bank.inputCopies[eye].Get(), 0, 0, 0, 0, bank.sources[eye].Get(), 0, nullptr);
            const auto& rect = layer.Viewport[eye];
            const XrRect2Di source{{rect.Pos.x, rect.Pos.y}, {rect.Size.w, rect.Size.h}};
            const ovrRecti destination{{static_cast<int>(eye) * m_fgEyeResolution.w, 0}, m_fgEyeResolution};
            renderDepth(bank.srvs[eye].Get(), bank.output.dsvs[bank.preparedImage].Get(), source, destination);
        }
    }

    void OpenXrRuntime::protectFrameGenerationSources(bool ordinaryLayerReads) {
        // Delivery NR returns private-colour input ownership separately. Native
        // NR may still read an aliased app image, so its successful capture also
        // needs this return edge. Ordinary layer reads, including a captured HUD, require it too.
        const bool hasDepthSources = m_precompositor.finalDepth[0] || m_precompositor.finalDepth[1];
        const bool hasGuideSources =
            m_frameGeneration && m_frameGeneration->depthGuidanceEnabled() &&
            (m_precompositor.originalFgDepth[0].source || m_precompositor.originalFgDepth[1].source);
        if ((m_precompositor.dlssnrSettings.enabled && m_deliveryTransport && !ordinaryLayerReads &&
             !m_fgDepthSnapshotForFrame && !hasDepthSources && !hasGuideSources) ||
            (!m_d3d11Context && !m_d3d12CommandQueue)) {
            return;
        }
        // Returning from EndFrame permits the app to reuse its images on
        // an independent queue. Order those future writes after both source
        // copies without a CPU wait or a dependency on FG synthesis.
        const auto complete = ++m_submissionFenceValue;
        const auto signalResult = m_ovrSubmissionContext->Signal(m_ovrSubmissionCompletionFence.Get(), complete);
        if (m_frameGeneration)
            m_frameGeneration->diagnostic("source-protection-Signal",
                                          m_frameBegun,
                                          m_ovrSubmissionContext.Get(),
                                          m_ovrSubmissionCompletionFence.Get(),
                                          complete,
                                          signalResult);
        CHECK_HRCMD(signalResult);
        m_ovrSubmissionContext->Flush();
        if (m_frameGeneration)
            m_frameGeneration->diagnostic("source-protection-Flush-void",
                                          m_frameBegun,
                                          m_ovrSubmissionContext.Get(),
                                          m_ovrSubmissionDevice.Get(),
                                          complete);
        orderApplicationAfterSourceReads(complete);
    }

    void OpenXrRuntime::orderApplicationAfterSourceReads(uint64_t complete) {
        if (!m_fgSourceFence11 && !m_fgSourceFence12) {
            wil::unique_handle handle;
            const auto exportResult =
                m_ovrSubmissionCompletionFence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, handle.put());
            if (m_frameGeneration)
                m_frameGeneration->diagnostic("source-protection-export11",
                                              m_frameBegun,
                                              m_ovrSubmissionCompletionFence.Get(),
                                              m_ovrSubmissionDevice.Get(),
                                              reinterpret_cast<uintptr_t>(handle.get()),
                                              exportResult);
            CHECK_HRCMD(exportResult);
            if (m_d3d12CommandQueue) {
                const auto importResult =
                    m_d3d12Device->OpenSharedHandle(handle.get(), IID_PPV_ARGS(&m_fgSourceFence12));
                if (m_frameGeneration)
                    m_frameGeneration->diagnostic("source-protection-import12",
                                                  m_frameBegun,
                                                  m_fgSourceFence12.Get(),
                                                  m_d3d12Device.Get(),
                                                  reinterpret_cast<uintptr_t>(handle.get()),
                                                  importResult);
                CHECK_HRCMD(importResult);
            } else {
                const auto importResult =
                    m_d3d11Device->OpenSharedFence(handle.get(), IID_PPV_ARGS(&m_fgSourceFence11));
                if (m_frameGeneration)
                    m_frameGeneration->diagnostic("source-protection-import11",
                                                  m_frameBegun,
                                                  m_fgSourceFence11.Get(),
                                                  m_d3d11Device.Get(),
                                                  reinterpret_cast<uintptr_t>(handle.get()),
                                                  importResult);
                CHECK_HRCMD(importResult);
            }
        }
        if (m_d3d12CommandQueue) {
            const auto waitResult = m_d3d12CommandQueue->Wait(m_fgSourceFence12.Get(), complete);
            if (m_frameGeneration)
                m_frameGeneration->diagnostic("application-Wait12",
                                              m_frameBegun,
                                              m_d3d12CommandQueue.Get(),
                                              m_fgSourceFence12.Get(),
                                              complete,
                                              waitResult);
            if (m_frameGeneration)
                m_frameGeneration->diagnostic(
                    "application-device12", m_frameBegun, m_d3d12Device.Get(), m_d3d12CommandQueue.Get(), 12);
            CHECK_HRCMD(waitResult);
        } else {
            const auto waitResult = m_d3d11Context->Wait(m_fgSourceFence11.Get(), complete);
            if (m_frameGeneration)
                m_frameGeneration->diagnostic("application-Wait11",
                                              m_frameBegun,
                                              m_d3d11Context.Get(),
                                              m_fgSourceFence11.Get(),
                                              complete,
                                              waitResult);
            if (m_frameGeneration)
                m_frameGeneration->diagnostic(
                    "application-device11", m_frameBegun, m_d3d11Device.Get(), m_d3d11Context.Get(), 11);
            CHECK_HRCMD(waitResult);
            m_d3d11Context->Flush();
            if (m_frameGeneration)
                m_frameGeneration->diagnostic(
                    "application-Flush-void", m_frameBegun, m_d3d11Context.Get(), m_d3d11Device.Get(), complete);
        }
    }

    void OpenXrRuntime::cleanupFrameGeneration() {
        if (m_fgDepthCompletionUnknown && m_deliveryTransport) {
            bool certified = true;
            for (size_t bank = 0; bank < m_fgDepthPresentationBanks.size(); ++bank)
                if (m_fgDepthPresentationBanks[bank].token && m_fgDepthPresentationBanks[bank].preparedImage >= 0)
                    certified &= m_fgDepthDelivery[bank].sourceReady != 0;
            if (certified) {
                m_deliveryTransport->drain();
                m_fgDepthCompletionUnknown = false;
            }
        }
        CHECK_MSG(!m_fgDepthCompletionUnknown, "FG depth completion unknown; retaining the complete graph");
        if (m_frameGeneration) {
            const auto deadline = std::chrono::steady_clock::now() + 10s;
            // The worker is joined at session teardown. Reconfiguration runs only
            // after admission with no active group. Cleanup is the sole event waiter.
            const auto settle = [&](OwnedFrameTransaction* transaction) {
                while (true) {
                    HANDLE event{};
                    HRESULT result;
                    if (transaction) {
                        result = m_frameGeneration->retire(*transaction);
                        if (result == VDXRFG_E_BUSY) {
                            result = m_frameGeneration->prepareRetirementWait(*transaction, event);
                            if (result == VDXRFG_E_BUSY) {
                                CHECK_MSG(event, "Missing FG cleanup retirement event");
                            } else if (result == S_OK) {
                                // The GPU may have finished between retire and
                                // registration. Retry before treating BUSY as private.
                                result = m_frameGeneration->retire(*transaction);
                            }
                        }
                    } else {
                        result = m_frameGeneration->shutdown(&event);
                    }
                    if (result != VDXRFG_E_BUSY) {
                        CHECK_HRCMD(result);
                        return;
                    }
                    const auto remaining =
                        std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
                    if (remaining <= 0ms)
                        CHECK_HRCMD(result);
                    if (event) {
                        const auto waited = WaitForSingleObject(event, static_cast<DWORD>(remaining.count()));
                        CHECK_MSG(waited == WAIT_OBJECT_0 || waited == WAIT_TIMEOUT, "FG cleanup event wait failed");
                        if (waited == WAIT_TIMEOUT)
                            CHECK_HRCMD(result);
                    } else {
                        // Private module holds (or unknown live tickets at shutdown)
                        // expose no fence. Preserve the bounded compatibility retry.
                        std::this_thread::sleep_for(1ms);
                    }
                }
            };
            for (auto* transaction :
                 {&m_fgTransactionForFrame, &m_fgTransactionForSubmission, &m_fgFailedTransaction}) {
                if (transaction->ticket.token)
                    settle(transaction);
            }
            // Failed settlement retains the graph and its registered events.
            settle(nullptr);
            m_frameGeneration.reset();
        }
        for (auto& bank : m_fgPresentationBanks) {
            for (auto& slice : bank) {
                slice.images.clear();
                if (slice.ovrSwapchain) {
                    destroySubmissionSwapchain(m_ovrSession, slice.ovrSwapchain);
                }
                slice = {};
            }
        }
        for (auto& bank : m_fgDepthPresentationBanks) {
            bank.sources = {};
            bank.inputCopies = {};
            bank.srvs = {};
            bank.output.dsvs.clear();
            bank.output.images.clear();
            if (bank.output.ovrSwapchain)
                destroySubmissionSwapchain(m_ovrSession, bank.output.ovrSwapchain);
            bank = {};
        }
        m_fgDepthSnapshotForFrame = false;
        m_fgDepthDelivery = {};
        m_precompositor.finalDepth = {};
        m_precompositor.originalFgDepth = {};
        m_fgEyeResolution = {};
        m_fgFormat = DXGI_FORMAT_UNKNOWN;
        m_fgDevice.Reset();
        m_fgSourceFence11.Reset();
        m_fgSourceFence12.Reset();
        m_fgPreviousCapturedTime = 0;
        m_fgFailedLayers.clear();
        m_frameGenerationCadence.reset();
        if (m_deliveryTransport)
            m_deliveryTransport->collectRetired();
    }

    void OpenXrRuntime::asyncFrameGenerationThread() {
        OwnedFrameTransaction transaction;
        std::vector<ovrLayer_Union> ownedLayers;
        DeliveryTransport::Batch ownedDelivery;
        long long nativeId{};
        unsigned governorCapacity = m_autoFgMaxMode.load();
        vdxr::auto_fg::Governor autoGovernor(static_cast<int>(governorCapacity),
                                             static_cast<int>(m_autoFgNextMode.load()));
        std::unique_ptr<AutoFgMeasurements> autoMeasurements;
        NativePrimeFenceSample priorNativeFence;
#ifdef VDXR_AUTO_NR_NVAPI
        AutoFgTransitionBoost transitionBoost;
#endif
        try {
            if (m_autoFgEnabled)
                autoMeasurements = std::make_unique<AutoFgMeasurements>();
            SetThreadPriority(GetCurrentThread(),
                              getSetting("async_submission_priority").value_or(THREAD_PRIORITY_TIME_CRITICAL));
            bool begun{};
            bool started{}, afterNativeGroup{};
            struct CompletedStereoFrame {
                ovrLayer_Union layer{};
                ovrViewScaleDesc scale{};
                uint64_t serial{}, throughSerial{}, ownerGeneration{}, ticketGeneration{}, historyEpoch{};
                int64_t contentTarget{};
                bool visible{};
                uint32_t bank{};
                int colourIndex{-1}, depthIndex{-1};
                double realEndReturn{};
            } retainedStereo;
            struct NativeTiming {
                bool enabled{};
                double waitEnter{}, waitReturn{}, predictionBefore{}, predictionAfter{};
                double beginLeaseEnter{}, beginLeaseAcquired{}, beginEnter{}, beginReturn{};
                int waitResult{}, beginResult{};
                unsigned waitAttempts{};
            } timing;
            const auto timingNow = [](bool enabled) { return enabled ? ovr_GetTimeInSeconds() : 0.; };
            double autoSdkMs{};
            const auto waitNative = [&] {
                autoSdkMs = 0;
                CHECK_MSG(nativeId != LLONG_MAX, "Frame-generation native ID exhausted");
                timing = {};
                timing.enabled = IsTraceEnabled();
                if (timing.enabled) {
                    timing.waitEnter = ovr_GetTimeInSeconds();
                    timing.predictionBefore = ovr_GetPredictedDisplayTime(m_ovrSession, nativeId);
                }
                // Timing wait is the SDK's main-thread operation; only the
                // render-thread Begin/End phases lease the immediate context.
                while (true) {
                    {
                        std::unique_lock lock(m_asyncSubmissionMutex);
                        if (m_terminateAsyncThread) {
                            return false;
                        }
                    }
                    const auto result = waitToBeginSubmissionFrame(m_ovrSession, nativeId);
                    if (timing.enabled) {
                        timing.waitReturn = ovr_GetTimeInSeconds();
                        timing.waitResult = static_cast<int>(result);
                        ++timing.waitAttempts;
                    }
                    if (result == ovrError_NotInitialized) {
                        std::unique_lock lock(m_asyncSubmissionMutex);
                        if (m_asyncSubmissionCondVar.wait_for(lock, 1ms, [&] { return m_terminateAsyncThread; })) {
                            return false;
                        }
                        continue; // No Begin occurred; retry the same native ID.
                    }
                    if (result == ovrError_Timeout) {
                        ErrorLog("Timeout in frame-generation submission thread; continuing native Begin.\n");
                    } else {
                        CHECK_OVRCMD(result);
                    }
                    break;
                }
                {
                    std::unique_lock lock(m_asyncSubmissionMutex);
                    // Do not repeatedly reacquire the context between native
                    // frames while an admitted producer is already waiting.
                    // Its grant ends at acquisition, so a later GPU-fence
                    // yield still permits this group to finish and retire.
                    m_asyncSubmissionCondVar.wait(lock, [&] {
                        return m_deliveryTransport || !m_fgProducerContextWaiting || m_terminateAsyncThread ||
                               m_asyncSubmissionError;
                    });
                    if (m_asyncSubmissionError) {
                        std::rethrow_exception(m_asyncSubmissionError);
                    }
                    if (m_terminateAsyncThread) {
                        return false;
                    }
                }
                return true;
            };
            const auto beginAfterWait = [&] {
                if (timing.enabled) {
                    timing.predictionAfter = ovr_GetPredictedDisplayTime(m_ovrSession, nativeId);
                }
                // Independent delivery keeps the SDK on its presentation
                // context. Its blocking Begin must not lease the producer's
                // unrelated context; the SDK rendering gate still applies.
                std::unique_lock contextLease(m_fgContextMutex, std::defer_lock);
                if (!m_deliveryTransport) {
                    timing.beginLeaseEnter = timingNow(timing.enabled);
                    contextLease.lock();
                    timing.beginLeaseAcquired = timingNow(timing.enabled);
                }
                timing.beginEnter = timingNow(timing.enabled || m_autoFgEnabled);
                const auto beginResult = beginSubmissionFrame(m_ovrSession, nativeId);
                timing.beginReturn = timingNow(timing.enabled || m_autoFgEnabled);
                if (m_autoFgEnabled)
                    autoSdkMs += (timing.beginReturn - timing.beginEnter) * 1000.;
                timing.beginResult = static_cast<int>(beginResult);
                CHECK_OVRCMD(beginResult);
                begun = true;
                return true;
            };
            const auto beginNative = [&] { return waitNative() && beginAfterWait(); };
            while (true) {
                bool beginBeforePacket{};
                {
                    std::unique_lock lock(m_asyncSubmissionMutex);
                    if (m_terminateAsyncThread) {
                        break;
                    }
                    // Ordinary native inputs clear FG history. The first returning capture
                    // must prime, so this one next physical ID cannot skip to a synthetic slot.
                    beginBeforePacket = !started || (afterNativeGroup && m_layersForAsyncSubmission.empty() &&
                                                     m_autoFgNextMode.load() == 1);
                }
                if (beginBeforePacket) {
                    if (!beginNative()) {
                        break;
                    }
                    started = true;
                }
                PredictionReservation reservation;
                uint64_t sourceSerial{};
                {
                    std::unique_lock lock(m_asyncSubmissionMutex);
                    if (m_layersForAsyncSubmission.empty()) {
                        m_asyncSubmissionReady = true;
                    }
                    m_asyncSubmissionCondVar.notify_all();
                    m_asyncSubmissionCondVar.wait(
                        lock, [&] { return m_terminateAsyncThread || !m_layersForAsyncSubmission.empty(); });
                    if (m_terminateAsyncThread) {
                        if (begun && !m_asyncSubmissionError) {
                            // Startup or ordinary Auto native can leave an open Begin without its packet.
                            // Teardown retains any queued transaction and its layers.
                            lock.unlock();
                            std::unique_lock contextLease(m_fgContextMutex, std::defer_lock);
                            if (!m_deliveryTransport)
                                contextLease.lock();
                            ovrLayerHeader disabled{};
                            disabled.Type = ovrLayerType_Disabled;
                            const ovrLayerHeader* layers[] = {&disabled};
                            CHECK_OVRCMD(endSubmissionFrame(m_ovrSession, nativeId, nullptr, layers, 1));
                        }
                        break;
                    }
                    ownedLayers.swap(m_layersForAsyncSubmission);
                    if (ownedLayers.front().Header.Type != ovrLayerType_Disabled)
                        sourceSerial = m_asyncNextFrameId; // Published with these layers under the mailbox lock.
                    ownedDelivery = std::move(m_deliveryForSubmission);
                    m_deliveryForSubmission = {};
                    transaction = std::move(m_fgTransactionForSubmission);
                    m_fgTransactionForSubmission = {};
                    reservation = m_fgReservationForSubmission;
                    m_fgActiveSubmission = true;
                    m_fgActiveOwnedPixels = transaction.ticket.token != 0;
                    m_fgWorkerGroupNativeId =
                        static_cast<uint64_t>(nativeId) + std::clamp(reservation.multiplier, 1u, 4u);
                    // The mailbox is empty, but a producer must not enqueue
                    // next-frame GPU waits ahead of this group's SDK copies.
                    m_asyncSubmissionReady = false;
                    m_asyncSubmissionCondVar.notify_all();
                }
                const bool hasGpuOutput = transaction.ticket.token != 0;
                const bool hasHud = hasGpuOutput && ownedLayers.size() == 2;
                const bool traceGroup = IsTraceEnabled();
                std::array<double, 4> readyEnter{}, readyReturn{}, copyQueued{}, copyObserved{};
                std::array<int, 4> preparedImages{{-1, -1, -1, -1}};
                const auto presentationRole = [&](FrameGenerationRole role) -> SwapchainSlice& {
                    const auto bank = role == FrameGenerationRole::real ? transaction.ticket.bank : 0u;
                    return m_fgPresentationBanks[bank][static_cast<unsigned>(role)];
                };
                const auto currentImage = [&](FrameGenerationRole role) {
                    auto& output = presentationRole(role);
                    int image{};
                    CHECK_OVRCMD(submissionSwapchainIndex(m_ovrSession, output.ovrSwapchain, &image));
                    CHECK_MSG(image >= 0 && static_cast<size_t>(image) < output.images.size(),
                              "Invalid FG compositor image");
                    return image;
                };
                const auto prepareRole = [&](FrameGenerationRole role, int reserved = -1) {
                    const unsigned index = static_cast<unsigned>(role);
                    auto& output = presentationRole(role);
                    const int image = reserved >= 0 ? reserved : currentImage(role);
                    preparedImages[index] = image;
                    CHECK_HRCMD(m_frameGeneration->copyOutput(transaction, role, output.images[image].Get()));
                    copyQueued[index] = timingNow(traceGroup);
                };
                const bool hasDepth = ownedLayers[0].Header.Type == ovrLayerType_EyeFovDepth;
                const unsigned cycles =
                    reservation.multiplier >= 1 && reservation.multiplier <= 4 ? reservation.multiplier : 1;
                const bool matchingReservation =
                    reservation.valid && reservation.nativeId == static_cast<uint64_t>(nativeId);
                AutoFgSource autoSource = AutoFgSource::unknown;
                const double firstTarget = xrTimeToOvrTime(reservation.firstTarget);
                // Only investigate a measured synthetic-slot shortfall. A healthy group
                // already demonstrates readiness with its S1 handoff.
                const bool measureSource = autoMeasurements && autoMeasurements->needsSourceObservation() &&
                                           reservation.autoGameplay && reservation.autoMode > 1 &&
                                           cycles == reservation.autoMode && matchingReservation &&
                                           !transaction.ticket.prime && transaction.producerFence &&
                                           reservation.sourceEndSeconds < firstTarget;
                struct DeadlineObservations {
                    AutoFgDeadlineWitness source, flowInput, flow, firstSynthetic, fullOutput;
                    struct Handoff {
                        double entry{}, returned{}, copyReady{};
                    };
                    std::array<Handoff, 3> handoffs{};
                };
                std::optional<DeadlineObservations> deadlineTrace;
                if (traceGroup && m_autoFgEnabled && matchingReservation && reservation.autoGameplay &&
                    reservation.autoMode == cycles && cycles > 1 && !transaction.ticket.prime) {
                    deadlineTrace.emplace();
                    if (reservation.sourceEndSeconds > 0)
                        deadlineTrace->source.observe(
                            reservation.sourceEndSeconds, reservation.sourceEndSeconds, false);
                }
                const bool traceTicket = deadlineTrace && hasGpuOutput && transaction.fullOutput.fence &&
                                         transaction.slots.count == cycles && transaction.producerFence &&
                                         transaction.ticket.current_serial == sourceSerial;
                const auto sampleDeadlineFences = [&] {
                    struct Probe {
                        ID3D12Fence* fence;
                        uint64_t targetValue;
                        AutoFgDeadlineWitness& witness;
                        ID3D12Fence* otherEye{};
                        uint64_t otherValue{};
                        AutoFgDeadlineState state{};
                    };
                    auto& trace = *deadlineTrace;
                    Probe probes[] = {
                        {transaction.producerFence, transaction.producerValue, trace.source},
                        {transaction.flowInput.fence.Get(), transaction.flowInput.value, trace.flowInput},
                        {transaction.flowDone.fence.Get(),
                         transaction.flowDone.value,
                         trace.flow,
                         transaction.flowOtherEye.fence.Get(),
                         transaction.flowOtherEye.value},
                        {transaction.firstSynthetic.fence.Get(),
                         transaction.firstSynthetic.value,
                         trace.firstSynthetic},
                        {transaction.fullOutput.fence.Get(), transaction.fullOutput.value, trace.fullOutput}};
                    // Bracket the whole nonblocking sample. Uncertainty across
                    // the target is preferable to extra clock reads per fence.
                    const auto before = ovr_GetTimeInSeconds();
                    for (auto& probe : probes)
                        probe.state =
                            sampleAutoFgPoint(probe.fence, probe.targetValue, probe.otherEye, probe.otherValue);
                    const auto after = ovr_GetTimeInSeconds();
                    for (auto& probe : probes) {
                        if (probe.state == AutoFgDeadlineState::unknown)
                            probe.witness.invalidate();
                        else
                            probe.witness.observe(before, after, probe.state == AutoFgDeadlineState::ready);
                    }
                };
                if (traceTicket)
                    sampleDeadlineFences();

                bool recheckSourceAfterTarget{};
                const auto observeAutoSource = [&](double beforeRead) {
                    const auto completed = transaction.producerFence->GetCompletedValue();
                    if (completed != UINT64_MAX) {
                        const bool ready = completed >= transaction.producerValue;
                        recheckSourceAfterTarget = !ready && beforeRead < firstTarget;
                        const auto afterRead = ready && beforeRead < firstTarget ? ovr_GetTimeInSeconds() : beforeRead;
                        autoSource = autoFgSourceAtDeadline(firstTarget, beforeRead, afterRead, ready);
                    }
                };
                if (measureSource)
                    observeAutoSource(ovr_GetTimeInSeconds());
                // Cross-group replay owns only the previous projection's pixels and pose.
                const bool autoFrameGroup = m_autoFgEnabled && reservation.autoMode > 1 && reservation.autoGameplay;
                const bool retainReal = hasGpuOutput && !hasHud && m_deliveryTransport &&
                                        (transaction.nrEnabled || autoFrameGroup) && matchingReservation &&
                                        reservation.shouldRender;
                const bool continuesRetainedLineage =
                    hasGpuOutput && retainedStereo.serial && !transaction.ticket.prime &&
                    retainedStereo.throughSerial == transaction.ticket.previous_serial &&
                    retainedStereo.ownerGeneration == transaction.ownerGeneration &&
                    retainedStereo.ticketGeneration == transaction.ticket.generation &&
                    retainedStereo.historyEpoch == reservation.historyEpoch;
                // Visibility is independent of the old layer remaining a
                // valid replay source, such as when paired depth disappears.
                const bool missedPredecessor =
                    continuesRetainedLineage && retainedStereo.serial != retainedStereo.throughSerial;
                const auto canRepeat = [&] {
                    if (!retainReal || !continuesRetainedLineage || cycles == 1 || transaction.slots.count != cycles ||
                        retainedStereo.layer.Header.Type != ownedLayers[0].Header.Type) {
                        return false;
                    }
                    const auto& colour =
                        m_fgPresentationBanks[retainedStereo.bank][static_cast<unsigned>(FrameGenerationRole::real)];
                    if (colour.images.size() < 2 ||
                        retainedStereo.layer.EyeFov.ColorTexture[0] != colour.ovrSwapchain ||
                        retainedStereo.colourIndex != colour.lastCommittedIndex) {
                        return false;
                    }
                    if (!hasDepth)
                        return true;
                    const auto& depth = m_fgDepthPresentationBanks[retainedStereo.bank].output;
                    return depth.images.size() > 1 &&
                           retainedStereo.layer.EyeFovDepth.DepthTexture[0] == depth.ovrSwapchain &&
                           retainedStereo.depthIndex == depth.lastCommittedIndex;
                };
                const auto currentRealInputReady = [&] {
                    CHECK_MSG(!m_deliveryTransport->completionUnknown(),
                              "Cannot repeat on an uncertain delivery graph");
                    const auto result = m_frameGeneration->realInputReady(transaction);
                    if (result != VDXRFG_E_BUSY)
                        CHECK_HRCMD(result);
                    const bool depthReady =
                        !hasDepth || m_deliveryTransport->fgDepthReady(m_fgDepthDelivery[transaction.ticket.bank]);
                    return result == S_OK && depthReady;
                };
                bool depthCopiedBeforeReal{};
                // A retired bank can rotate while its last committed stereo pair
                // is still replayable. Protect that pair on both sides of Begin.
                const auto stageReal = [&](bool protectReplay = false) {
                    const auto bank = transaction.ticket.bank;
                    const bool sameBank = protectReplay && retainedStereo.bank == bank;
                    const int image = sameBank ? currentImage(FrameGenerationRole::real) : -1;
                    if (sameBank && image == retainedStereo.colourIndex)
                        return false;
                    if (m_deliveryTransport && hasDepth) {
                        const auto& batch = m_fgDepthDelivery[bank];
                        if (protectReplay) {
                            const auto& depth = m_fgDepthPresentationBanks[bank];
                            CHECK_MSG(
                                !m_fgDepthCompletionUnknown && depth.token == transaction.ticket.token &&
                                    depth.preparedImage >= 0 && batch.serial == transaction.ticket.current_serial &&
                                    batch.images.size() == 1 && batch.images[0].sourceIndex == depth.preparedImage,
                                "Mismatched deferred FG depth receipt");
                        }
                        if (!m_deliveryTransport->copy(batch, sameBank ? retainedStereo.depthIndex : -1))
                            return false;
                        depthCopiedBeforeReal = true;
                    }
                    prepareRole(FrameGenerationRole::real, image);
                    return true;
                };
                bool deferredReal{};
                if (hasGpuOutput) {
                    std::unique_lock contextLease(m_fgContextMutex);
                    if (hasHud) {
                        // Deliver any pending HUD update once before admitting the next producer.
                        // Every current-group End uses the committed native image and B's quad pose.
                        m_deliveryTransport->execute(ownedDelivery);
                    }
                    if (!canRepeat())
                        retainedStereo = {};
                    // No current dependency may get ahead of a possible repeat
                    // on P. An already-ready B keeps the existing staging order.
                    deferredReal = transaction.nrEnabled && retainedStereo.serial && !currentRealInputReady();
                    if (!deferredReal)
                        stageReal();
                } else {
                    retainedStereo = {};
                    if (m_deliveryTransport) {
                        std::unique_lock contextLease(m_fgContextMutex);
                        m_deliveryTransport->execute(ownedDelivery);
                    }
                }
                // A skipped B never becomes the visible predecessor for S1/S2.
                bool generated = hasGpuOutput && !transaction.ticket.prime && matchingReservation && !missedPredecessor;
                if (!matchingReservation) {
                    m_fgNeedReprime = m_fgTimelineReanchor = true;
                }
                // Closed native cycles can omit expired original slots. An
                // already-begun cycle still needs its matching End; do not
                // assume that the SDK permits replacing that open cycle.
                const bool skipExpiredThree =
                    generated && !begun && cycles == 3 && !deferredReal && transaction.slots.count == cycles &&
                    m_hubrisFrameGeneration.load(std::memory_order_acquire) &&
                    ovrTimeToXrTime(ovr_GetTimeInSeconds()) >= transaction.slots.targets[cycles - 1];
                const bool recoverExpiredSlots = generated && !begun && (cycles == 4 || skipExpiredThree);
                const bool recoverReadyContent =
                    generated && !begun && !recoverExpiredSlots && m_deliveryTransport && (cycles == 2 || cycles == 3);
                const bool afterLateB = (recoverReadyContent || (cycles == 4 && recoverExpiredSlots)) &&
                                        autoFrameGroup && retainReal && retainedStereo.serial &&
                                        retainedStereo.visible && retainedStereo.realEndReturn >= firstTarget;
                // Comparison arm: retain preparation and producer admission
                // before the SDK's blocking timing calls. Recovery and
                // independent-End lease release remain enabled.
                bool stopping{};
                unsigned firstUsefulSlot{};
                AutoFgReadyS1 autoReadyS1{};
                const auto awaitRole = [&](FrameGenerationRole role, int64_t target) {
                    const auto deadline = xrTimeToOvrTime(target);
                    const auto realDeadline = xrTimeToOvrTime(transaction.slots.targets[transaction.slots.count - 1]);
                    const auto index = static_cast<unsigned>(role);
                    readyEnter[index] = timingNow(traceGroup);
                    const auto finish = [&](bool result) {
                        readyReturn[index] = timingNow(traceGroup);
                        return result;
                    };
                    while (true) {
                        {
                            std::unique_lock lock(m_asyncSubmissionMutex);
                            if (m_terminateAsyncThread) {
                                return finish(false);
                            }
                        }
                        HANDLE completionEvent{};
                        HRESULT result;
                        {
                            std::unique_lock contextLease(m_fgContextMutex);
                            const auto now = ovr_GetTimeInSeconds();
                            // A ready S can still preserve this group's motion
                            // before B is due. Past its own slot, only observe
                            // readiness: never register or wait for pending work.
                            if (now >= realDeadline) {
                                return finish(false);
                            }
                            result = m_frameGeneration->prepareOutputReadyWait(
                                transaction, completionEvent, role, now < deadline);
                        }
                        if (result != VDXRFG_E_BUSY) {
                            CHECK_HRCMD(result);
                            const double observed = ovr_GetTimeInSeconds();
                            if (result == S_OK && reservation.autoMode > 1 && role == FrameGenerationRole::synthetic1 &&
                                !autoReadyS1.serial)
                                autoReadyS1 = {transaction.ticket.current_serial, observed};
                            return finish(observed < realDeadline);
                        }
                        if (!completionEvent || ovr_GetTimeInSeconds() >= deadline) {
                            return finish(false);
                        }
                        // A timeout checks only cancellation and the role
                        // deadline. Revisit GPU readiness/context ownership on
                        // an actual wake, or once at the deadline; a pending
                        // event registration stays valid across these checks.
                        while (true) {
                            const auto waited = WaitForSingleObject(completionEvent, 1);
                            if (waited == WAIT_FAILED) {
                                CHECK_HRCMD(HRESULT_FROM_WIN32(GetLastError()));
                            }
                            CHECK_MSG(waited == WAIT_OBJECT_0 || waited == WAIT_TIMEOUT, "FG ready event wait failed");
                            if (waited == WAIT_OBJECT_0) {
                                break;
                            }
                            {
                                std::unique_lock lock(m_asyncSubmissionMutex);
                                if (m_terminateAsyncThread) {
                                    return finish(false);
                                }
                            }
                            if (ovr_GetTimeInSeconds() >= deadline) {
                                break;
                            }
                        }
                    }
                };
                std::array<AutoFgEnd, 4> autoEnds;
                unsigned autoEndCount{};
                bool retainedMissNoted{};
                const auto noteRetainedPresentationMiss = [&] {
                    if (!retainedMissNoted) {
                        noteFrameGenerationPresentationMiss();
                        retainedMissNoted = true;
                    }
                };
                const auto skipExpiredReplaySlots = [&](unsigned slot) {
                    if (cycles == 4 && !begun) {
                        const auto now = ovrTimeToXrTime(ovr_GetTimeInSeconds());
                        while (slot < cycles - 1 && now >= transaction.slots.targets[slot + 1]) {
                            ++slot;
                            noteRetainedPresentationMiss();
                        }
                        nativeId = static_cast<long long>(reservation.nativeId + slot);
                    }
                    return slot;
                };
                unsigned firstReplaySlot{};
                bool visibleS1Replay{};
                // Auto must advance the visible predecessor at least once per group.
                // Preserve the independent replay path until B. At B use the normal
                // GPU-ordered colour and depth copies even if NR is still in flight.
                const auto stageDeferredReal = [&](unsigned slot) {
                    if (!currentRealInputReady() && !(autoFrameGroup && slot == cycles - 1))
                        return;
                    if (!stageReal(cycles == 3 && slot == 1))
                        return;
                    deferredReal = false;
                    // A replay or a skipped slot consumed only that slot. Recover
                    // a completed tail at its original fraction. An invisible
                    // S1 replay cannot establish a visible 3x predecessor.
                    if (autoFrameGroup && slot && slot < cycles - 1 && !missedPredecessor && retainedStereo.visible &&
                        (cycles != 3 || visibleS1Replay) && m_frameGeneration->ready(transaction) &&
                        ovrTimeToXrTime(ovr_GetTimeInSeconds()) < transaction.slots.targets[slot + 1]) {
                        firstUsefulSlot = slot;
                        for (unsigned tail = slot; tail < cycles - 1; ++tail)
                            prepareRole(transaction.slots.roles[tail]);
                        generated = true;
                    }
                };
                if (deferredReal && autoFrameGroup && generated && !begun && reservation.period > 0) {
                    // The SDK can return an entire group before S1's photon
                    // target. Give pending NR the ordinary S1 completion event
                    // for at most one slot, reserving a full slot of render lead.
                    const auto now = ovrTimeToXrTime(ovr_GetTimeInSeconds());
                    if (firstTarget > 0 && transaction.slots.targets[0] - now >= 2 * reservation.period &&
                        awaitRole(FrameGenerationRole::synthetic1, now + reservation.period)) {
                        std::unique_lock contextLease(m_fgContextMutex);
                        stageDeferredReal(0);
                    }
                }
                if (deferredReal) {
                    // Honour the native render lead. Do not wait for S1's
                    // full slot deadline when there is already a ready pair.
                    if (!begun) {
                        firstReplaySlot = skipExpiredReplaySlots(0);
                        if (firstReplaySlot)
                            generated = false; // An elapsed initial slot cannot become a new synthetic sample.
                        stopping = !beginNative();
                    }
                    if (!stopping) {
                        std::unique_lock contextLease(m_fgContextMutex);
                        stageDeferredReal(firstReplaySlot);
                    }
                }
                // A deferred B can become ready during Begin. Prepare the
                // already-open slot normally, then keep the closed-slot skip
                // policy for any subsequent 4x slots that expire.
                if (generated && !firstReplaySlot && !deferredReal && !stopping && (!recoverExpiredSlots || begun)) {
                    generated = awaitRole(FrameGenerationRole::synthetic1, transaction.slots.targets[0]);
                    if (!generated) {
                        noteFrameGenerationPresentationMiss();
                    }
                }
                std::unique_lock contextLease(m_fgContextMutex);
                if (deferredReal)
                    generated = false;
                // A visible late B already occupies this expired S1. Omit only
                // an unopened slot, after staging B and verifying full synthesis.
                // The successor still needs its ordinary destination copy and
                // completion check. Never shift its ID, target or stereo pose.
                const bool omittedLateS1 = afterLateB && recoverReadyContent &&
                                           reservation.period == 1'000'000'000 / 144 && !begun && generated &&
                                           !deferredReal && !stopping && !firstReplaySlot && nativeId < LLONG_MAX - 1 &&
                                           autoS1ExpiredAt144(reservation,
                                                              ovrTimeToXrTime(retainedStereo.realEndReturn),
                                                              ovrTimeToXrTime(ovr_GetTimeInSeconds())) &&
                                           m_frameGeneration->ready(transaction);
                if (omittedLateS1) {
                    firstUsefulSlot = firstReplaySlot = 1;
                    ++nativeId;
                    noteRetainedPresentationMiss();
                    if (cycles == 2)
                        generated = false;
                }
                if (generated && (!firstReplaySlot || omittedLateS1) && !stopping && (!recoverExpiredSlots || begun)) {
                    // Only S1 may be complete. Do not queue an unresolved tail
                    // dependency ahead of its native handoff or independent B.
                    const unsigned copies = (omittedLateS1 || m_frameGeneration->ready(transaction)) ? cycles - 1 : 1;
                    for (unsigned slot = firstUsefulSlot; slot < copies; ++slot) {
                        prepareRole(transaction.slots.roles[slot]);
                    }
                }
                bool admissionOpened{};
                const auto openAdmission = [&] {
                    if (admissionOpened || deferredReal)
                        return;
                    bool currentCopiesQueued = true;
                    if (generated)
                        for (unsigned slot = firstUsefulSlot; slot < cycles - 1; ++slot)
                            currentCopiesQueued &=
                                preparedImages[static_cast<unsigned>(transaction.slots.roles[slot])] >= 0;
                    const bool ready = !hasGpuOutput || (!m_fgNeedReprime && currentCopiesQueued &&
                                                         m_frameGeneration->ready(transaction));
                    if (ready) {
                        std::unique_lock lock(m_asyncSubmissionMutex);
                        m_asyncSubmissionReady = true;
                        admissionOpened = true;
                        m_asyncSubmissionCondVar.notify_all();
                    }
                };
                if (m_deliveryTransport) {
                    // The current copies precede any next-producer work.
                    // Admit that work before the SDK timing/Begin calls when
                    // the existing full-output ownership predicate permits it.
                    // With S1 omitted there is no native cycle to hide a
                    // producer lease ahead of B. Admit at commit instead.
                    if (!omittedLateS1 || cycles != 2)
                        openAdmission();
                }
                if (!begun && !recoverExpiredSlots && !stopping) {
                    // Prepare subsequent groups before the SDK's timing wait.
                    // Waiting first leaves only its short render lead for
                    // cross-API destination copies and completion polling.
                    contextLease.unlock();
                    stopping = !beginNative();
                }
                // Acquire the producer lease below only if presentation still
                // needs mutable FG state or pending-copy settlement.
                bool committedReal{};
                ovrLayer_Union realLayer{};
                ovrLayer_Union lastSyntheticLayer{};
                unsigned lastSyntheticSlot = cycles;
                bool lastSyntheticVisible{};
                bool realPresented{};
                bool repeatedStereo{};
                CompletedStereoFrame completedStereo;
                // Worker-local immutable handoff owners. The active group pins
                // its native chains, current-bank batch and State-owned event;
                // neither opposite-bank capture nor quiescent reset can replace
                // them. Keeping one Transfer retains its depth chain without a
                // per-frame vector allocation or changing failure-bank ownership.
                FrameGeneration::LastRoleWaitReceipt lastRoleWait;
                bool lastRolePresentationOnly{};
                bool lastRoleWaitFirstWait{};
                ovrTextureSwapChain receiptSelectedChain{}, receiptRealChain{}, receiptDepthChain{};
                int receiptSelectedImage{-1}, receiptRealImage{-1}, receiptDepthImage{-1};
                ComPtr<ID3D11Texture2D> receiptDepthDestination;
                DeliveryTransport::Transfer receiptDepthTransfer;
                const DeliveryTransport::Batch* receiptDepthBatch{};
                uint64_t receiptDepthSourceReady{}, receiptDepthSerial{};
                const auto checkReceiptResult = [&](HRESULT result) {
                    if (result == VDXRFG_E_POISONED) {
                        // Only an actual MAX sample enters this serialized
                        // unknown-completion path. OS wait failure retains the
                        // original HRESULT and ordinary failed-group owners.
                        std::exception_ptr fault;
                        try {
                            CHECK_HRCMD(result);
                        } catch (...) {
                            fault = std::current_exception();
                        }
                        {
                            std::unique_lock lock(m_asyncSubmissionMutex);
                            if (!m_asyncSubmissionError)
                                m_asyncSubmissionError = fault;
                            m_asyncSubmissionReady = false;
                            m_asyncSubmissionCondVar.notify_all();
                        }
                        // Publish cancellation before acquiring S: an admitted
                        // producer can be holding S while awaiting this group.
                        if (!contextLease.owns_lock())
                            contextLease.lock();
                        m_frameGeneration->poisonLastRoleWait(lastRoleWait);
                    }
                    if (result != VDXRFG_E_BUSY)
                        CHECK_HRCMD(result);
                    return result;
                };
                const auto receiptCopyReady = [&](FrameGenerationRole role) {
                    if (!lastRoleWait.consumerFence)
                        return m_frameGeneration->copyReady(transaction, role);
                    CHECK_MSG(lastRoleWait.healthy(), "FG last-role graph is poisoned");
                    CHECK_MSG(role == FrameGenerationRole::real ||
                                  static_cast<unsigned>(role) == lastRoleWait.selectedRole,
                              "FG last-role receipt role changed");
                    // Replace the original B probe at the same site, retaining
                    // device-removal detection even after entry certification.
                    return checkReceiptResult(lastRoleWait.observe(role)) == S_OK;
                };
                const auto validateReceiptHandoff = [&](FrameGenerationRole role, bool repeated) {
                    if (!lastRoleWait.consumerFence)
                        return;
                    CHECK_MSG(lastRoleWait.healthy(), "FG last-role graph is poisoned");
                    {
                        std::unique_lock lock(m_asyncSubmissionMutex);
                        if (m_asyncSubmissionError)
                            std::rethrow_exception(m_asyncSubmissionError);
                    }
                    CHECK_MSG(transaction.ownerGeneration == lastRoleWait.ownerGeneration &&
                                  transaction.ticket.generation == lastRoleWait.ticketGeneration &&
                                  transaction.ticket.token == lastRoleWait.ticketToken &&
                                  transaction.ticket.previous_serial == lastRoleWait.previousSerial &&
                                  transaction.ticket.current_serial == lastRoleWait.serial &&
                                  transaction.ticket.bank == lastRoleWait.bank,
                              "FG last-role receipt owner changed");
                    if (!repeated || role == FrameGenerationRole::real) {
                        const bool real = role == FrameGenerationRole::real;
                        CHECK_MSG(real || static_cast<unsigned>(role) == lastRoleWait.selectedRole,
                                  "FG last-role handoff role changed");
                        const int image = real ? receiptRealImage : receiptSelectedImage;
                        const auto chain = real ? receiptRealChain : receiptSelectedChain;
                        const auto destination =
                            real ? lastRoleWait.realDestination.Get() : lastRoleWait.selectedDestination.Get();
                        auto& output = presentationRole(role);
                        CHECK_MSG(preparedImages[static_cast<unsigned>(role)] == image && image >= 0 &&
                                      static_cast<size_t>(image) < output.images.size() &&
                                      output.ovrSwapchain == chain && output.images[image].Get() == destination,
                                  "FG last-role prepared image changed");
                        if (real && receiptDepthBatch) {
                            const auto& depth = m_fgDepthPresentationBanks[lastRoleWait.bank];
                            const auto& batch = m_fgDepthDelivery[lastRoleWait.bank];
                            CHECK_MSG(&batch == receiptDepthBatch && batch.sourceReady == receiptDepthSourceReady &&
                                          batch.serial == receiptDepthSerial && batch.images.size() == 1 &&
                                          batch.images[0].owner == receiptDepthTransfer.owner &&
                                          batch.images[0].sourceIndex == receiptDepthTransfer.sourceIndex &&
                                          depth.token == lastRoleWait.ticketToken &&
                                          depth.preparedImage == receiptDepthImage &&
                                          depth.output.ovrSwapchain == receiptDepthChain && receiptDepthImage >= 0 &&
                                          static_cast<size_t>(receiptDepthImage) < depth.output.images.size() &&
                                          depth.output.images[receiptDepthImage].Get() == receiptDepthDestination.Get(),
                                      "FG last-role real depth pair changed");
                        }
                    }
                };
                for (unsigned slot = firstReplaySlot; slot < cycles && !stopping; ++slot) {
                    bool stagedFixedS2{};
                    if (deferredReal) {
                        if (contextLease.owns_lock())
                            contextLease.unlock();
                        const bool recoverS2 =
                            cycles == 3 && slot == 1 && !begun && recoverReadyContent && visibleS1Replay &&
                            retainedStereo.visible && reservation.period > 0 &&
                            (!m_autoFgEnabled ? !reservation.autoMode : autoFrameGroup && reservation.autoMode == 3);
                        const auto beforeMidpoint = [&] {
                            return ovrTimeToXrTime(ovr_GetTimeInSeconds()) <
                                   transaction.slots.targets[1] + reservation.period / 2;
                        };
                        // The first replay consumed S1 only. Let the destination copies
                        // overlap the existing SDK calls, including when the source
                        // finishes in Wait. Leave admission closed until after Begin.
                        const auto tryStageS2 = [&] {
                            std::unique_lock lease(m_fgContextMutex, std::try_to_lock);
                            if (!lease || !currentRealInputReady())
                                return;
                            HANDLE unused{};
                            const auto status = m_frameGeneration->prepareOutputReadyWait(
                                transaction, unused, FrameGenerationRole::synthetic2, false);
                            if (status == VDXRFG_E_BUSY)
                                return;
                            CHECK_HRCMD(status);
                            if (!beforeMidpoint() || !stageReal(true))
                                return;
                            prepareRole(FrameGenerationRole::synthetic2);
                            firstUsefulSlot = 1;
                            generated = true;
                            deferredReal = false;
                        };
                        if (!begun) {
                            slot = skipExpiredReplaySlots(slot);
                            if (recoverS2)
                                tryStageS2();
                            if (!waitNative())
                                break;
                            if (recoverS2 && deferredReal)
                                tryStageS2();
                            if (!beginAfterWait())
                                break;
                        }
                        if (slot != firstReplaySlot) {
                            contextLease.lock();
                            if (deferredReal) {
                                stageDeferredReal(slot);
                            } else if (!autoFrameGroup) {
                                // Fixed 3x has no copy-wait budget here. A failed
                                // probe must stay rejected even if the copy finishes
                                // during ordinary late-slot selection below.
                                stagedFixedS2 = true;
                                const auto status =
                                    m_frameGeneration->copyStatus(transaction, FrameGenerationRole::synthetic2);
                                if (status != VDXRFG_E_BUSY)
                                    CHECK_HRCMD(status);
                                generated = status == S_OK && beforeMidpoint();
                            }
                            if (generated)
                                openAdmission();
                        }
                        if (deferredReal) {
                            // Re-submit the previous committed colour/depth
                            // pair, including its original tracking metadata.
                            // No new Commit and no P wait for this ticket.
                            if (contextLease.owns_lock())
                                contextLease.unlock();
                            // The retained submission bypasses the ordinary slot trace.
                            // Observe both eyes at that decision when recording is armed.
                            if (traceTicket)
                                sampleDeadlineFences();
                            const ovrLayerHeader* layers[] = {&retainedStereo.layer.Header};
                            const auto endEnter = timingNow(m_autoFgEnabled);
                            const auto result = endSubmissionFrame(m_ovrSession,
                                                                   nativeId,
                                                                   &retainedStereo.scale,
                                                                   layers,
                                                                   1,
                                                                   retainedStereo.serial,
                                                                   FrameGenerationRole::real);
                            if (m_autoFgEnabled) {
                                const auto end = ovr_GetTimeInSeconds();
                                if (takeAutoFgSourceRecheck(recheckSourceAfterTarget, firstTarget, end))
                                    observeAutoSource(end);
                                autoEnds[autoEndCount++] = {end,
                                                            0,
                                                            autoSdkMs + (end - endEnter) * 1000.,
                                                            retainedStereo.serial,
                                                            static_cast<unsigned>(FrameGenerationRole::real),
                                                            slot,
                                                            false,
                                                            result == ovrSuccess,
                                                            false,
                                                            true};
                            }
                            ++nativeId;
                            begun = false;
                            CHECK_OVRCMD(result);
                            if (slot == 0)
                                visibleS1Replay = result == ovrSuccess;
                            repeatedStereo = true;
                            noteRetainedPresentationMiss();
                            continue;
                        }
                    }
                    // Last new acquisition of this retained lease in this
                    // iteration, not total wait/hold time. Zero means no new
                    // acquisition; a lease inherited from preparation may exist.
                    double leaseEnter{}, leaseAcquired{};
                    if (recoverExpiredSlots && generated && !begun && slot < cycles - 1) {
                        while (slot < cycles - 1) {
                            // A slightly late ready image is still useful until
                            // the next original slot. Never bunch up obsolete
                            // images or relabel S3 with S1's target/fraction.
                            const auto now = ovrTimeToXrTime(ovr_GetTimeInSeconds());
                            while (slot < cycles - 1 && now >= transaction.slots.targets[slot + 1]) {
                                ++slot;
                                noteRetainedPresentationMiss();
                            }
                            firstUsefulSlot = slot;
                            if (slot == cycles - 1)
                                break;
                            const auto role = transaction.slots.roles[slot];
                            if (preparedImages[static_cast<unsigned>(role)] < 0) {
                                if (contextLease.owns_lock())
                                    contextLease.unlock();
                                if (!awaitRole(role, transaction.slots.targets[slot])) {
                                    ++slot;
                                    firstUsefulSlot = slot;
                                    noteRetainedPresentationMiss();
                                    continue;
                                }
                                leaseEnter = timingNow(traceGroup);
                                contextLease.lock();
                                leaseAcquired = timingNow(traceGroup);
                                const unsigned copies = m_frameGeneration->ready(transaction) ? cycles - 1 : slot + 1;
                                for (unsigned tail = slot; tail < copies; ++tail)
                                    if (preparedImages[static_cast<unsigned>(transaction.slots.roles[tail])] < 0)
                                        prepareRole(transaction.slots.roles[tail]);
                                // Acquiring the producer context or preparing
                                // copies can consume a slot. Reselect before
                                // beginning any native cycle, never afterwards.
                                continue;
                            }
                            // A queued destination copy is not a ready image.
                            // If its own deadline has passed, try the next role
                            // before opening a native cycle. Add no copy wait.
                            if (now >= transaction.slots.targets[slot] &&
                                !m_frameGeneration->copyReady(transaction, role)) {
                                ++slot;
                                firstUsefulSlot = slot;
                                noteRetainedPresentationMiss();
                                continue;
                            }
                            break;
                        }
                        if (slot == cycles - 1) {
                            generated = false;
                            noteRetainedPresentationMiss();
                        }
                        nativeId = static_cast<long long>(reservation.nativeId + slot);
                        if (m_deliveryTransport)
                            openAdmission();
                        if (contextLease.owns_lock())
                            contextLease.unlock();
                    }
                    if (!recoverExpiredSlots && generated && slot && slot < cycles - 1 &&
                        preparedImages[static_cast<unsigned>(transaction.slots.roles[slot])] < 0) {
                        // Prepare the tail as soon as it exists, before the
                        // next native timing wait. Admission stays closed until
                        // every current copy is ahead of the next NR/app Wait.
                        if (contextLease.owns_lock())
                            contextLease.unlock();
                        const bool outputReady =
                            awaitRole(transaction.slots.roles[slot], transaction.slots.targets[slot]);
                        leaseEnter = timingNow(traceGroup);
                        contextLease.lock();
                        leaseAcquired = timingNow(traceGroup);
                        if (outputReady) {
                            for (unsigned tail = slot; tail < cycles - 1; ++tail)
                                prepareRole(transaction.slots.roles[tail]);
                            openAdmission();
                        } else {
                            generated = false;
                            noteFrameGenerationPresentationMiss();
                        }
                        contextLease.unlock();
                    }
                    if (!begun && !beginNative()) {
                        break;
                    }
                    // SDK reservations stay consecutive across omissions. Content
                    // can advance after a blocking Begin, but never before its
                    // original time or backwards after B has been presented.
                    unsigned contentSlot = slot;
                    const auto reservedTarget = reservation.firstTarget + slot * reservation.period;
                    // A native cycle is already open. Prefer replay past the midpoint unless
                    // the late-B probe below can recover a completed S1. Its successor,
                    // especially B, keeps its original SDK ID, pose and schedule.
                    bool expiredAutoSlot{};
                    if (autoFrameGroup && retainReal && generated && !realPresented && slot < cycles - 1 &&
                        reservation.period > 0) {
                        const auto begunAt = ovrTimeToXrTime(timing.beginReturn);
                        // Once B is due, keep the normal recovery that can deliver it immediately.
                        expiredAutoSlot = begunAt >= reservedTarget + reservation.period / 2 &&
                                          begunAt < transaction.slots.targets[cycles - 1];
                    }
                    bool replayLateSynthetic =
                        expiredAutoSlot && lastSyntheticSlot < cycles - 1 && lastSyntheticVisible;
                    bool replayPreviousReal = expiredAutoSlot && lastSyntheticSlot >= cycles - 1 &&
                                              retainedStereo.serial && retainedStereo.visible;
                    if (recoverReadyContent && !repeatedStereo && !generated && !realPresented && !slot &&
                        !admissionOpened) {
                        // Source work can finish inside the blocking SDK Begin
                        // after missing its first deadline. Recover it without
                        // another source wait or waiting for the producer lock.
                        const bool alreadyOwned = contextLease.owns_lock();
                        const auto recoveryLeaseEnter = timingNow(traceGroup);
                        if (alreadyOwned || contextLease.try_lock()) {
                            if (!alreadyOwned) {
                                leaseEnter = recoveryLeaseEnter;
                                leaseAcquired = timingNow(traceGroup);
                            }
                            const auto now = ovrTimeToXrTime(ovr_GetTimeInSeconds());
                            if (now < transaction.slots.targets[cycles - 1] && m_frameGeneration->ready(transaction)) {
                                contentSlot = cycles == 3 && now >= transaction.slots.targets[1] ? 1u : 0u;
                                firstUsefulSlot = contentSlot;
                                for (unsigned tail = contentSlot; tail < cycles - 1; ++tail) {
                                    const auto role = transaction.slots.roles[tail];
                                    if (preparedImages[static_cast<unsigned>(role)] < 0)
                                        prepareRole(role);
                                }
                                generated = true;
                                // All new current copies still precede any
                                // next-producer work. Keep the lease through
                                // existing selected-copy qualification below.
                                openAdmission();
                            } else if (!alreadyOwned) {
                                contextLease.unlock();
                            }
                        }
                    }
                    double copyWaitEnter{}, copyWaitReturn{};
                    bool recoveredCopyReady{};
                    // If the previous B ran through S1, a completed copy can still beat a replay.
                    // Keep replay selected until the probe succeeds. Never reopen the ordinary
                    // copy wait or reacquire a producer lease just to salvage an expired S1.
                    const bool probeExpiredS1 = replayPreviousReal && afterLateB && !slot &&
                                                !lastRoleWait.consumerFence &&
                                                (admissionOpened || contextLease.owns_lock());
                    // At 4x only an already opened S1 may enter here. Unopened slots
                    // retain the pre-Begin skip policy above.
                    if ((recoverReadyContent && !replayLateSynthetic && !replayPreviousReal) || probeExpiredS1) {
                        const auto now = ovrTimeToXrTime(ovr_GetTimeInSeconds());
                        if (realPresented || slot == cycles - 1 || now >= transaction.slots.targets[cycles - 1]) {
                            // A failed S1 probe must leave the original replay state intact.
                            // In particular, 4x still needs generated to skip expired S2/S3.
                            if (!probeExpiredS1)
                                generated = false;
                        } else if (afterLateB && generated && !lastRoleWait.consumerFence &&
                                   now >= reservation.firstTarget &&
                                   (lastSyntheticSlot == cycles || lastSyntheticVisible)) {
                            // B consumed S1's deadline. Probe after any source
                            // recovery in Begin. A 3x S2 cycle must check its own
                            // copy even if S1 completed inside the second Wait.
                            const unsigned due = cycles == 3 && now >= transaction.slots.targets[1] ? 1u : contentSlot;
                            const auto role = transaction.slots.roles[due];
                            if (lastSyntheticSlot == cycles || due > lastSyntheticSlot) {
                                const bool staged = preparedImages[static_cast<unsigned>(role)] >= 0;
                                const auto halfSlot = transaction.slots.targets[due] + reservation.period / 2;
                                const bool canFinishS1 = !slot && !due && (admissionOpened || contextLease.owns_lock());
                                // Accept S1 for up to one existing copy-event budget beyond the
                                // midpoint. At 144 Hz this still leaves 2.47 ms before S2 or B.
                                const auto expires =
                                    halfSlot +
                                    (canFinishS1 ? (std::min<XrDuration>)(1'000'000, reservation.period / 4) : 0);
                                if (staged && now < expires && (!probeExpiredS1 || canFinishS1)) {
                                    auto status = m_frameGeneration->copyStatus(transaction, role);
                                    // S1 and an early 3x S2 can each use their own copy
                                    // event. Stop budgeting at S2 (B at 2x). Never wait
                                    // on a later role inside S1 or borrow from B for S2.
                                    const auto latestStart =
                                        (std::min)(halfSlot, transaction.slots.targets[1] - 1'000'000);
                                    bool waited{};
                                    if (status == VDXRFG_E_BUSY && !probeExpiredS1 && slot == due &&
                                        (admissionOpened || contextLease.owns_lock()) &&
                                        ovrTimeToXrTime(ovr_GetTimeInSeconds()) < latestStart) {
                                        // Replace the ordinary wait through the next target
                                        // with at most one 1 ms request on the worker's own
                                        // copy. No producer lock acquisition or second wait.
                                        if (admissionOpened && contextLease.owns_lock())
                                            contextLease.unlock();
                                        copyWaitEnter = timingNow(traceGroup);
                                        status = m_frameGeneration->waitForCopy(transaction, role, 1);
                                        copyWaitReturn = timingNow(traceGroup);
                                        waited = true;
                                    }
                                    if (status != VDXRFG_E_BUSY) {
                                        CHECK_HRCMD(status);
                                        if ((!canFinishS1 && !waited) ||
                                            ovrTimeToXrTime(ovr_GetTimeInSeconds()) < expires) {
                                            contentSlot = due;
                                            recoveredCopyReady = true;
                                            replayPreviousReal = false;
                                        }
                                    }
                                }
                                if (!recoveredCopyReady) {
                                    replayPreviousReal = lastSyntheticSlot == cycles;
                                    replayLateSynthetic = !replayPreviousReal;
                                }
                            }
                        } else if (cycles == 3 && !stagedFixedS2 && now >= transaction.slots.targets[1] &&
                                   preparedImages[static_cast<unsigned>(FrameGenerationRole::synthetic2)] >= 0 &&
                                   receiptCopyReady(FrameGenerationRole::synthetic2)) {
                            // Only a completed local copy may replace obsolete
                            // S1 here; never queue or wait on a future S2.
                            contentSlot = 1;
                            generated = true;
                        } else if (lastSyntheticSlot < cycles - 1 && (!generated || slot < lastSyntheticSlot)) {
                            contentSlot = lastSyntheticSlot;
                            generated = true;
                        }
                    }
                    // Only the selected image must be complete for this handoff.
                    // Waiting for a later copy can strand a ready image behind
                    // the admitted producer's unrelated context lease. All
                    // images and the highest consumer fence remain owned until
                    // retirement, independently of this per-image readiness.
                    const auto currentCopyRole =
                        generated ? transaction.slots.roles[contentSlot] : FrameGenerationRole::real;
                    const bool pacingReplay = replayLateSynthetic || replayPreviousReal;
                    bool independentPresentation =
                        pacingReplay || (hasGpuOutput && m_deliveryTransport && admissionOpened &&
                                         (recoveredCopyReady || receiptCopyReady(currentCopyRole)));
                    if (independentPresentation) {
                        if (contextLease.owns_lock()) {
                            contextLease.unlock();
                        }
                    } else if (!contextLease.owns_lock()) {
                        leaseEnter = timingNow(traceGroup);
                        contextLease.lock();
                        leaseAcquired = timingNow(traceGroup);
                    }
                    std::array<const ovrLayerHeader*, ovrMaxLayerCount> pointers{};
                    unsigned layerCount{};
                    ovrLayer_Union layer{};
                    FrameGenerationRole selectedRole = FrameGenerationRole::real;
                    bool repeatedSynthetic{};
                    bool selectedCopyObserved = independentPresentation;
                    double commitEnter{}, commitReturn{};
                    int commitResult{};
                    if (pacingReplay) {
                        if (replayPreviousReal) {
                            layer = retainedStereo.layer;
                        } else {
                            contentSlot = lastSyntheticSlot;
                            selectedRole = transaction.slots.roles[contentSlot];
                            repeatedSynthetic = true;
                            layer = lastSyntheticLayer;
                        }
                        pointers[layerCount++] = &layer.Header;
                        noteRetainedPresentationMiss();
                    } else if (hasGpuOutput) {
                        auto role = generated ? transaction.slots.roles[contentSlot] : FrameGenerationRole::real;
                        // Keep each image's original fraction. Recovery can use
                        // a later prepared image or repeat a qualified current-
                        // group image; an already-presented B stays absorbing.
                        if (generated && slot < cycles - 1) {
                            if (!copyWaitEnter)
                                copyWaitEnter = timingNow(traceGroup);
                            bool copyCompleted = recoveredCopyReady;
                            bool copyStopping{};
                            const auto advancePreparedContent = [&] {
                                if (!recoverReadyContent || cycles != 3 || contentSlot != 0 ||
                                    preparedImages[static_cast<unsigned>(FrameGenerationRole::synthetic2)] < 0)
                                    return false;
                                const auto now = ovrTimeToXrTime(ovr_GetTimeInSeconds());
                                if (now < transaction.slots.targets[1] || now >= transaction.slots.targets[2])
                                    return false;
                                // Prepared means its synthesis source was
                                // already complete. Never sacrifice an owned,
                                // ready image to reacquire a busy producer lease.
                                if (!contextLease.owns_lock() &&
                                    !m_frameGeneration->copyReady(transaction, FrameGenerationRole::synthetic2))
                                    return false;
                                contentSlot = 1;
                                role = FrameGenerationRole::synthetic2;
                                return true;
                            };
                            while (!recoveredCopyReady) {
                                advancePreparedContent();
                                // Wait only for a queued, source-ready local
                                // copy, up to the next ORIGINAL content target.
                                // There is at most one forward S1->S2 advance.
                                const auto deadline = xrTimeToOvrTime(
                                    transaction.slots.targets[contentSlot + (recoverReadyContent ? 1 : 0)]);
                                bool copyIsReady =
                                    (independentPresentation && role == currentCopyRole) || receiptCopyReady(role);
                                while (!copyIsReady && ovr_GetTimeInSeconds() < deadline) {
                                    const auto remainingMs = (deadline - ovr_GetTimeInSeconds()) * 1000;
                                    const auto timeoutMs =
                                        static_cast<DWORD>(std::clamp(std::ceil(remainingMs), 1., 5.));
                                    HRESULT result = S_FALSE;
                                    if (!lastRoleWait.consumerFence && contextLease.owns_lock() && hasGpuOutput &&
                                        m_deliveryTransport && admissionOpened && begun && generated &&
                                        slot < cycles - 1 && contentSlot == cycles - 2 &&
                                        role == transaction.slots.roles[cycles - 2]) {
                                        bool copiesStaged = !m_fgNeedReprime;
                                        for (unsigned tail = firstUsefulSlot; tail < cycles - 1; ++tail)
                                            copiesStaged &=
                                                preparedImages[static_cast<unsigned>(transaction.slots.roles[tail])] >=
                                                0;
                                        const auto realIndex = static_cast<unsigned>(FrameGenerationRole::real);
                                        const auto selectedIndex = static_cast<unsigned>(role);
                                        auto& selected = presentationRole(role);
                                        auto& real = presentationRole(FrameGenerationRole::real);
                                        const int selectedImage = preparedImages[selectedIndex];
                                        const int realImage = preparedImages[realIndex];
                                        const bool imagesValid =
                                            selectedImage >= 0 && realImage >= 0 &&
                                            static_cast<size_t>(selectedImage) < selected.images.size() &&
                                            static_cast<size_t>(realImage) < real.images.size() &&
                                            selected.ovrSwapchain && real.ovrSwapchain;
                                        const bool hasDepth = ownedLayers[0].Header.Type == ovrLayerType_EyeFovDepth;
                                        auto& depth = m_fgDepthPresentationBanks[transaction.ticket.bank];
                                        const auto& batch = m_fgDepthDelivery[transaction.ticket.bank];
                                        const bool depthCertified =
                                            !hasDepth ||
                                            (depthCopiedBeforeReal && !m_fgDepthCompletionUnknown &&
                                             depth.token == transaction.ticket.token && depth.preparedImage >= 0 &&
                                             static_cast<size_t>(depth.preparedImage) < depth.output.images.size() &&
                                             depth.output.ovrSwapchain &&
                                             batch.serial == transaction.ticket.current_serial && batch.sourceReady &&
                                             batch.images.size() == 1 && batch.images[0].owner &&
                                             batch.images[0].sourceIndex == depth.preparedImage);
                                        if (copiesStaged && imagesValid && depthCertified) {
                                            FrameGeneration::LastRoleWaitReceipt candidate;
                                            result = m_frameGeneration->prepareLastRoleWaitReceipt(
                                                transaction,
                                                role,
                                                selected.images[selectedImage].Get(),
                                                real.images[realImage].Get(),
                                                candidate);
                                            if (result == VDXRFG_E_BUSY) {
                                                const VdxrLastRoleWaitFactsV1 facts{
                                                    sizeof(VdxrLastRoleWaitFactsV1),
                                                    1,
                                                    cycles,
                                                    candidate.selectedRole,
                                                    candidate.ownerGeneration,
                                                    candidate.ticketGeneration,
                                                    candidate.ticketToken,
                                                    candidate.serial,
                                                    candidate.selectedValue,
                                                    candidate.realValue,
                                                    candidate.completedValue,
                                                    candidate.bank,
                                                    fg_live::identitiesValidated | fg_live::independentDelivery |
                                                        fg_live::admissionOpened | fg_live::requiredCopiesStaged |
                                                        fg_live::nativeCycleOpen | fg_live::depthOrderingCertified |
                                                        fg_live::originalWaitRequested |
                                                        (candidate.fullOutputObserved ? fg_live::fullOutputObserved
                                                                                      : 0u) |
                                                        (candidate.healthy() ? fg_live::graphHealthy : 0u)};
                                                const auto authorized = fg_live::authorizeCpp(facts);
                                                // Valid native receipts can be waited under S
                                                // even when the guard rejects release (eg B pending).
                                                lastRoleWait = std::move(candidate);
                                                lastRoleWaitFirstWait = true;
                                                receiptSelectedChain = selected.ovrSwapchain;
                                                receiptRealChain = real.ovrSwapchain;
                                                receiptSelectedImage = selectedImage;
                                                receiptRealImage = realImage;
                                                if (hasDepth) {
                                                    receiptDepthChain = depth.output.ovrSwapchain;
                                                    receiptDepthImage = depth.preparedImage;
                                                    receiptDepthDestination = depth.output.images[depth.preparedImage];
                                                    receiptDepthTransfer = batch.images[0];
                                                    receiptDepthBatch = &batch;
                                                    receiptDepthSourceReady = batch.sourceReady;
                                                    receiptDepthSerial = batch.serial;
                                                }
                                                if (authorized == 1) {
                                                    contextLease.unlock();
                                                    lastRolePresentationOnly = true;
                                                    independentPresentation = true;
                                                }
                                            }
                                        }
                                    }
                                    if (lastRoleWait.consumerFence) {
                                        result =
                                            checkReceiptResult(lastRoleWait.wait(timeoutMs, lastRoleWaitFirstWait));
                                        lastRoleWaitFirstWait = false;
                                    } else if (result == S_FALSE)
                                        result = m_frameGeneration->waitForCopy(transaction, role, timeoutMs);
                                    if (result != VDXRFG_E_BUSY) {
                                        CHECK_HRCMD(result);
                                    }
                                    {
                                        std::unique_lock lock(m_asyncSubmissionMutex);
                                        if (m_terminateAsyncThread) {
                                            copyStopping = true;
                                            break;
                                        }
                                        if (result == S_OK) {
                                            copyIsReady = true;
                                            break;
                                        }
                                    }
                                    copyIsReady = receiptCopyReady(role);
                                }
                                copyCompleted = copyIsReady || receiptCopyReady(role);
                                if (copyStopping || !advancePreparedContent())
                                    break;
                            }
                            const auto selectionTime = copyCompleted ? ovrTimeToXrTime(ovr_GetTimeInSeconds()) : 0;
                            const bool lateCopy =
                                copyCompleted && selectionTime > transaction.slots.targets[contentSlot];
                            const bool retainLateCopy =
                                selectionTime < transaction.slots.targets[cycles - 1] &&
                                (!stagedFixedS2 ||
                                 selectionTime < transaction.slots.targets[1] + reservation.period / 2);
                            if (!copyCompleted || (lateCopy && !retainLateCopy)) {
                                if (recoverReadyContent && !realPresented && lastSyntheticSlot < cycles - 1 &&
                                    ovrTimeToXrTime(ovr_GetTimeInSeconds()) < transaction.slots.targets[cycles - 1]) {
                                    contentSlot = lastSyntheticSlot;
                                    role = transaction.slots.roles[contentSlot];
                                    selectedCopyObserved = true;
                                } else {
                                    generated = false;
                                    role = FrameGenerationRole::real;
                                    selectedCopyObserved = false;
                                }
                                noteFrameGenerationPresentationMiss();
                            } else {
                                // Use authoritative completion from the first
                                // probe, an allowed wait, or the final probe.
                                // Keep the fraction and order until B is due;
                                // then prefer fresh B over stale interpolation.
                                if (lateCopy)
                                    noteRetainedPresentationMiss();
                                selectedCopyObserved = true;
                                copyObserved[static_cast<unsigned>(role)] = timingNow(traceGroup);
                            }
                            if (!copyWaitReturn)
                                copyWaitReturn = timingNow(traceGroup);
                        }
                        selectedRole = role;
                        const unsigned index = static_cast<unsigned>(role);
                        if (role == FrameGenerationRole::real && committedReal) {
                            layer = realLayer;
                        } else if (recoverReadyContent && role != FrameGenerationRole::real &&
                                   contentSlot == lastSyntheticSlot) {
                            // Commit advances the native chain. A successful
                            // current-group image repeats using End alone.
                            layer = lastSyntheticLayer;
                            repeatedSynthetic = true;
                        } else {
                            auto& output = presentationRole(role);
                            const int image = preparedImages[index];
                            CHECK_MSG(image >= 0, "Unprepared FG compositor image");
                            validateReceiptHandoff(role, false);
                            commitEnter = timingNow(traceGroup);
                            const auto committed = commitSubmissionSwapchain(m_ovrSession, output.ovrSwapchain);
                            commitReturn = timingNow(traceGroup);
                            commitResult = static_cast<int>(committed);
                            CHECK_OVRCMD(committed);
                            output.lastCommittedIndex = image;
                            ovrTextureSwapChain depth{};
                            if (role == FrameGenerationRole::real &&
                                ownedLayers[0].Header.Type == ovrLayerType_EyeFovDepth) {
                                auto& bank = m_fgDepthPresentationBanks[transaction.ticket.bank];
                                CHECK_MSG(bank.token == transaction.ticket.token && bank.preparedImage >= 0 &&
                                              static_cast<size_t>(bank.preparedImage) < bank.output.images.size(),
                                          "Unprepared FG real depth image");
                                // A partial pair commit must fail with both
                                // owners retained, never submit mismatched B.
                                if (m_deliveryTransport)
                                    m_deliveryTransport->commitCopied(receiptDepthBatch
                                                                          ? *receiptDepthBatch
                                                                          : m_fgDepthDelivery[transaction.ticket.bank]);
                                else
                                    CHECK_OVRCMD(commitSubmissionSwapchain(m_ovrSession, bank.output.ovrSwapchain));
                                bank.output.lastCommittedIndex = bank.preparedImage;
                                depth = bank.output.ovrSwapchain;
                            }
                            layer = frameGenerationPresentationLayer(
                                ownedLayers[0], role, output.ovrSwapchain, depth, m_fgEyeResolution);
                            if (role == FrameGenerationRole::real) {
                                realLayer = layer;
                                committedReal = true;
                            }
                        }
                        pointers[layerCount++] = &layer.Header;
                        if (hasHud)
                            pointers[layerCount++] = &ownedLayers[1].Header;
                    } else {
                        // Unsupported composition preserves the complete layer
                        // list. Only transition reservations have padding repeats.
                        for (const auto& original : ownedLayers) {
                            if (layerCount == pointers.size()) {
                                break;
                            }
                            pointers[layerCount++] = &original.Header;
                        }
                    }
                    ovrViewScaleDesc scale{};
                    if (replayPreviousReal)
                        scale = retainedStereo.scale;
                    else {
                        scale.HmdToEyePose[0] = m_cachedEyeInfo[0].HmdToEyePose;
                        scale.HmdToEyePose[1] = m_cachedEyeInfo[1].HmdToEyePose;
                        scale.HmdSpaceToWorldScaleInMeters = 1.f;
                    }
                    if (!pacingReplay && (!slot || recoverExpiredSlots || (omittedLateS1 && slot == 1))) {
                        openAdmission();
                    }
                    // Copy settlement can make a previously pending image
                    // independent. The SDK's P-only End no longer needs to
                    // hold the producer lease after that dependency completes.
                    const bool settledSyntheticFour = generated && cycles == 4 && slot < cycles - 1 &&
                                                      m_deliveryTransport && !repeatedSynthetic &&
                                                      selectedRole != FrameGenerationRole::real && selectedCopyObserved;
                    if ((recoverReadyContent || settledSyntheticFour) && admissionOpened && contextLease.owns_lock() &&
                        (selectedCopyObserved || receiptCopyReady(selectedRole))) {
                        contextLease.unlock();
                        independentPresentation = true;
                    }
                    if (!replayPreviousReal)
                        validateReceiptHandoff(selectedRole, repeatedSynthetic);
                    if (lastRolePresentationOnly)
                        independentPresentation = !contextLease.owns_lock();
                    const auto selectedContentSlot =
                        selectedRole == FrameGenerationRole::real ? cycles - 1 : contentSlot;
                    const auto handoffSerial = replayPreviousReal ? retainedStereo.serial
                                               : hasGpuOutput     ? transaction.ticket.current_serial
                                                                  : sourceSerial;
                    if (traceTicket && slot < cycles - 1)
                        sampleDeadlineFences();
                    const auto endEnter = timingNow(timing.enabled || m_autoFgEnabled);
                    const auto result = endSubmissionFrame(
                        m_ovrSession, nativeId, &scale, pointers.data(), layerCount, handoffSerial, selectedRole);
                    const auto endReturn = timingNow(timing.enabled || m_autoFgEnabled);
                    if (m_autoFgEnabled) {
                        const bool expected = selectedContentSlot == slot && !repeatedSynthetic && !replayPreviousReal;
                        if (traceTicket && slot < cycles - 1 && expected && result == ovrSuccess &&
                            selectedRole == transaction.slots.roles[slot]) {
                            deadlineTrace->handoffs[slot] = {
                                endEnter, endReturn, copyObserved[static_cast<unsigned>(selectedRole)]};
                        }
                        if (takeAutoFgSourceRecheck(recheckSourceAfterTarget, firstTarget, endReturn))
                            observeAutoSource(endReturn);
                        autoEnds[autoEndCount++] = {endReturn,
                                                    xrTimeToOvrTime(reservedTarget),
                                                    autoSdkMs + (endReturn - endEnter) * 1000.,
                                                    handoffSerial,
                                                    static_cast<unsigned>(selectedRole),
                                                    slot,
                                                    expected,
                                                    result == ovrSuccess,
                                                    selectedRole == FrameGenerationRole::real && !replayPreviousReal,
                                                    repeatedSynthetic || replayPreviousReal,
                                                    autoReadyS1};
                    }
                    TraceLoggingWrite(
                        log::g_traceProvider,
                        "FG_Present",
                        TLArg(nativeId, "NativeId"),
                        TLArg(replayPreviousReal ? retainedStereo.serial : transaction.ticket.current_serial, "Serial"),
                        TLArg(slot, "Slot"),
                        TLArg(selectedContentSlot, "ContentSlot"),
                        TLArg(cycles, "Slots"),
                        TLArg(skipExpiredThree ? cycles - 1 : (omittedLateS1 && slot == 1 ? 1u : 0u),
                              "ExpiredClosedSlotsSkipped"),
                        TLArg(layerCount, "LayerCount"),
                        TLArg(hasHud, "CapturedHud"),
                        TLArg(selectedRole != FrameGenerationRole::real, "Synthetic"),
                        TLArg(repeatedSynthetic, "SyntheticRepeat"),
                        TLArg(selectedRole == FrameGenerationRole::real && slot < cycles - 1, "PaddingRepeat"),
                        TLArg(static_cast<int>(result), "Result"));
                    if (timing.enabled && traceGroup) {
                        const auto role = static_cast<unsigned>(selectedRole);
                        const auto requestedRole =
                            slot < transaction.slots.count ? static_cast<unsigned>(transaction.slots.roles[slot]) : 2u;
                        const int64_t target = reservation.valid ? reservedTarget : 0;
                        const int64_t contentTarget = replayPreviousReal ? retainedStereo.contentTarget
                                                      : selectedRole == FrameGenerationRole::real
                                                          ? reservation.currentTarget
                                                          : transaction.slots.targets[selectedContentSlot];
                        const float fraction =
                            selectedRole == FrameGenerationRole::real ? 1.f : transaction.slots.fractions[contentSlot];
                        TraceLoggingWrite(
                            log::g_traceProvider,
                            "FG_NativeTiming",
                            TLArg(nativeId, "NativeId"),
                            TLArg(reservation.nativeId, "ReservedNativeId"),
                            TLArg(replayPreviousReal ? retainedStereo.serial : transaction.ticket.current_serial,
                                  "Serial"),
                            TLArg(slot, "Slot"),
                            TLArg(selectedContentSlot, "ContentSlot"),
                            TLArg(cycles, "Slots"),
                            TLArg(role, "Role"),
                            TLArg(requestedRole, "RequestedRole"),
                            TLArg(fraction, "Fraction"),
                            TLArg(target, "ReservedPhotonTarget"),
                            TLArg(contentTarget, "ContentPhotonTarget"),
                            TLArg(selectedRole == FrameGenerationRole::real
                                      ? contentTarget
                                      : transaction.slots.synthesisTime(selectedContentSlot),
                                  "SynthesisSampleTime"),
                            TLArg(reservation.period, "NativePeriod"),
                            TLArg(timing.waitEnter, "WaitEnter"),
                            TLArg(timing.waitReturn, "WaitReturn"),
                            TLArg(timing.waitResult, "WaitResult"),
                            TLArg(timing.waitAttempts, "WaitAttempts"),
                            TLArg(timing.predictionBefore, "PredictionBeforeWait"),
                            TLArg(timing.predictionAfter, "PredictionAfterWait"),
                            TLArg(timing.beginLeaseEnter, "BeginLeaseEnter"),
                            TLArg(timing.beginLeaseAcquired, "BeginLeaseAcquired"),
                            TLArg(timing.beginEnter, "BeginEnter"),
                            TLArg(timing.beginReturn, "BeginReturn"),
                            TLArg(timing.beginResult, "BeginResult"),
                            TLArg(leaseEnter, "PresentLeaseEnter"),
                            TLArg(leaseAcquired, "PresentLeaseAcquired"),
                            TLArg(independentPresentation, "IndependentPresentation"),
                            TLArg(readyEnter[role], "ReadyWaitEnter"),
                            TLArg(readyReturn[role], "ReadyWaitReturn"),
                            TLArg(readyEnter[requestedRole], "RequestedReadyWaitEnter"),
                            TLArg(readyReturn[requestedRole], "RequestedReadyWaitReturn"),
                            TLArg(pacingReplay ? 0. : copyQueued[role], "CopyQueued"),
                            TLArg(pacingReplay ? 0. : copyObserved[role], "CopyObservedComplete"),
                            TLArg(copyWaitEnter, "CopyWaitEnter"),
                            TLArg(copyWaitReturn, "CopyWaitReturn"),
                            TLArg(commitEnter, "CommitEnter"),
                            TLArg(commitReturn, "CommitReturn"),
                            TLArg(commitResult, "CommitResult"),
                            TLArg(endEnter, "EndEnter"),
                            TLArg(endReturn, "EndReturn"),
                            TLArg(static_cast<int>(result), "EndResult"));
                    }
                    // An attempted cycle is never reused, including End failure.
                    ++nativeId;
                    begun = false;
                    CHECK_OVRCMD(result);
                    if (retainReal && selectedRole == FrameGenerationRole::real && committedReal && !pacingReplay &&
                        !completedStereo.serial) {
                        const auto bank = transaction.ticket.bank;
                        completedStereo = {layer,
                                           scale,
                                           transaction.ticket.current_serial,
                                           transaction.ticket.current_serial,
                                           transaction.ownerGeneration,
                                           transaction.ticket.generation,
                                           reservation.historyEpoch,
                                           reservation.currentTarget,
                                           result == ovrSuccess,
                                           bank,
                                           preparedImages[static_cast<unsigned>(FrameGenerationRole::real)],
                                           hasDepth ? m_fgDepthPresentationBanks[bank].output.lastCommittedIndex : -1};
                    }
                    if (completedStereo.serial && slot + 1 == cycles && result == ovrSuccess)
                        completedStereo.realEndReturn = endReturn;
                    if (recoverReadyContent && slot + 1 == cycles - 1) {
                        // Only B remains. An abandoned, unqueued synthetic
                        // cannot hold admission; full output readiness and
                        // retirement of every queued copy still apply.
                        firstUsefulSlot = cycles - 1;
                    }
                    if ((recoverReadyContent || autoFrameGroup) && hasGpuOutput && !pacingReplay) {
                        if (selectedRole == FrameGenerationRole::real) {
                            realPresented = true;
                        } else {
                            lastSyntheticSlot = contentSlot;
                            lastSyntheticLayer = layer;
                            lastSyntheticVisible = result == ovrSuccess;
                        }
                    }
                    // Output can finish during End, including repeated B.
                    // Reopen under the same ownership predicate before another
                    // blocking Begin can strand the next producer until retire.
                    // A pacing replay may run without the producer lease even when
                    // admission is closed. The next normal slot owns that decision.
                    if (!pacingReplay)
                        openAdmission();
                    if (contextLease.owns_lock()) {
                        contextLease.unlock();
                    }
                }
                if (contextLease.owns_lock()) {
                    contextLease.unlock();
                }
                if (deadlineTrace) {
                    if (traceTicket)
                        sampleDeadlineFences();
                    // Recovery can skip original slots or submit different content.
                    for (unsigned slot = 0; slot < cycles - 1; ++slot) {
                        const auto target = reservation.firstTarget + slot * reservation.period;
                        const auto deadline = xrTimeToOvrTime(target);
                        const auto& trace = *deadlineTrace;
                        const auto& synthetic =
                            slot == 0 && transaction.firstSynthetic.fence ? trace.firstSynthetic : trace.fullOutput;
                        const auto& handoff = trace.handoffs[slot];
                        AutoFgDeadlineWitness copy;
                        if (handoff.copyReady > 0)
                            copy.observe(handoff.copyReady, handoff.copyReady, true);
                        const auto attribution = classifyAutoFgDeadline(deadline,
                                                                        trace.source,
                                                                        trace.flowInput,
                                                                        trace.flow,
                                                                        synthetic,
                                                                        copy,
                                                                        handoff.entry,
                                                                        handoff.returned,
                                                                        handoff.entry > 0);
                        TraceLoggingWrite(log::g_traceProvider,
                                          "FG_AutoDeadline",
                                          TLArg(reservation.nativeId + slot, "NativeId"),
                                          TLArg(reservation.historyEpoch, "HistoryEpoch"),
                                          TLArg(sourceSerial, "Serial"),
                                          TLArg(traceTicket ? transaction.ticket.previous_serial : 0, "PreviousSerial"),
                                          TLArg(traceTicket ? transaction.ticket.generation : 0, "TicketGeneration"),
                                          TLArg(traceTicket ? transaction.ticket.token : 0, "Ticket"),
                                          TLArg(reservation.autoMode, "Multiplier"),
                                          TLArg(slot, "Slot"),
                                          TLArg(target, "Target"),
                                          TLArg(static_cast<unsigned>(attribution), "Attribution"),
                                          TLArg(static_cast<unsigned>(trace.source.at(deadline)), "Source"),
                                          TLArg(static_cast<unsigned>(trace.flowInput.at(deadline)), "FlowInput"),
                                          TLArg(static_cast<unsigned>(trace.flow.at(deadline)), "Flow"),
                                          TLArg(static_cast<unsigned>(synthetic.at(deadline)), "Synthesis"),
                                          TLArg(static_cast<unsigned>(copy.at(deadline)), "Copy"),
                                          TLArg(handoff.entry, "EndEnter"),
                                          TLArg(handoff.returned, "EndReturn"));
                    }
                }
                if (autoMeasurements && (!matchingReservation || !autoEndCount)) {
                    autoMeasurements->discardShortfall();
                    autoMeasurements->cancelNativeRetry();
                }
                if (autoMeasurements && autoEndCount) {
                    const auto currentNativeFence =
                        NativePrimeFenceSample::from(reservation, autoEnds[0], autoEndCount);
                    const auto capacity = m_autoFgMaxMode.load();
                    if (capacity != governorCapacity) {
                        autoMeasurements->cancelNativeRetry();
                        governorCapacity = capacity;
                        autoGovernor = vdxr::auto_fg::Governor(static_cast<int>(capacity));
                    }
                    const bool operational = reservation.autoMode == 1 || hasGpuOutput;
                    if (const auto window = autoMeasurements->group(
                            reservation,
                            autoEnds,
                            autoEndCount,
                            transaction.ticket.prime,
                            operational,
                            autoSource,
                            reservation.autoNrEnabled && matchingReservation ? &autoGovernor : nullptr)) {
                        auto fenceStatus = vdxr::auto_fg::NativePrimeFence::Unchecked;
                        uint64_t fenceCompleted{};
                        double priorFenceAgeMs = vdxr::auto_fg::Unknown;
                        const auto checkFence = [&] {
                            // The early producer signal is available only for the separate D3D11 submission device.
                            if (!reservation.nativeAppFenceDomain)
                                return fenceStatus = vdxr::auto_fg::NativePrimeFence::Unsupported;
                            const auto domain = reinterpret_cast<uintptr_t>(m_d3d11Fence.Get());
                            const double now = ovr_GetTimeInSeconds();
                            if (priorNativeFence.value)
                                priorFenceAgeMs = (now - priorNativeFence.issued) * 1000.;
                            fenceStatus =
                                priorNativeFence.check(currentNativeFence, now, window->distinctHz, domain, [&] {
                                    return fenceCompleted = m_d3d11Fence->GetCompletedValue();
                                });
                            return fenceStatus;
                        };
                        const auto decision =
                            autoMeasurements->observe(autoGovernor, *window, matchingReservation, checkFence);
                        if (traceGroup && window->measuredGroups) {
                            TraceLoggingWrite(log::g_traceProvider,
                                              "FG_AutoWindow",
                                              TLArg(window->epoch, "Epoch"),
                                              TLArg(window->endSeconds, "EndSeconds"),
                                              TLArg(window->durationSeconds, "DurationSeconds"),
                                              TLArg(window->mode, "ActualMode"),
                                              TLArg(autoGovernor.stableMode(), "StableMode"),
                                              TLArg(decision.mode, "NextMode"),
                                              TLArg(static_cast<unsigned>(decision.action), "Action"),
                                              TLArg(decision.reason, "Reason"),
                                              TLArg(window->nrEnabled, "NrEnabled"),
                                              TLArg(window->refreshHz, "RefreshHz"),
                                              TLArg(window->distinctHz, "DistinctHz"),
                                              TLArg(window->p99GapMs, "P99GapMs"),
                                              TLArg(window->repeatFraction, "RepeatFraction"),
                                              TLArg(window->missedFraction, "MissedFraction"),
                                              TLArg(window->p95RealAgeMs, "P95RealAgeMs"),
                                              TLArg(window->measuredGroups, "Groups"),
                                              TLArg(window->gpuSamples, "GpuSamples"),
                                              TLArg(window->appCpuP75Ms, "AppCpuP75Ms"),
                                              TLArg(window->appGpuP75Ms, "AppGpuP75Ms"),
                                              TLArg(window->nativeTrialWitness, "NativeTrialWitness"),
                                              TLArg(static_cast<unsigned>(fenceStatus), "NativePrimeFence"),
                                              TLArg(priorNativeFence.value, "PriorFenceValue"),
                                              TLArg(fenceCompleted, "FenceCompleted"),
                                              TLArg(priorFenceAgeMs, "PriorFenceAgeMs"),
                                              TLArg(window->steady, "Steady"),
                                              TLArg(window->runtimeCadenceOk, "RuntimeCadenceOk"),
                                              TLArg(window->appLimited, "AppLimited"),
                                              TLArg(window->gpuHeadroomOk, "GpuHeadroomOk"),
                                              TLArg(window->currentGpuBudgetOk, "CurrentGpuBudgetOk"),
                                              TLArg(window->slotDeadlinesOk, "SlotDeadlinesOk"),
                                              TLArg(window->workerDeadlinesOk, "WorkerDeadlinesOk"),
                                              TLArg(window->qualityOk, "QualityOk"),
                                              TLArg(window->sourceLate, "SourceLate"),
                                              TLArg(window->nrShortfall, "NrShortfall"),
                                              TLArg(window->nrSustained, "NrSustained"),
                                              TLArg(window->nrRoomForTwo, "NrRoomForTwo"),
                                              TLArg(window->cpuProbe, "CpuProbe"),
                                              TLArg(window->lowerGpuLimited, "LowerGpuLimited"),
                                              TLArg(window->longPause, "LongPause"));
                        }
                        const auto nextMode = static_cast<uint32_t>(decision.mode);
                        const auto oldMode = m_autoFgNextMode.exchange(nextMode);
                        if (oldMode != nextMode) {
                            TraceLoggingWrite(log::g_traceProvider,
                                              "FG_AutoDecision",
                                              TLArg(window->mode, "PreviousMode"),
                                              TLArg(decision.mode, "NextMode"),
                                              TLArg(window->distinctHz, "DistinctHz"),
                                              TLArg(window->p99GapMs, "P99GapMs"),
                                              TLArg(window->missedFraction, "MissedFraction"),
                                              TLArg(decision.reason, "Reason"));
#ifdef VDXR_AUTO_NR_NVAPI
                            if (oldMode == 1 && nextMode == 3 && window->mode == 1 && window->nrEnabled == 0 &&
                                decision.action == vdxr::auto_fg::Action::Probe && matchingReservation &&
                                reservation.autoMode == 1 && reservation.autoGameplay && !reservation.autoNrEnabled &&
                                reservation.shouldRender && fenceStatus == vdxr::auto_fg::NativePrimeFence::Ready &&
                                // Only hint on light native workloads. The period is in ns, GPU time in ms.
                                std::isfinite(window->appGpuP75Ms) && window->appGpuP75Ms > 0 &&
                                window->appGpuP75Ms < static_cast<double>(reservation.period) / 2'000'000. &&
                                m_frameGenerationBackend == 0 && m_gpuVendor == 0x10de && m_d3d11Device &&
                                !isD3D12Session() && m_deliveryTransport && !m_useApplicationDeviceForSubmission) {
                                transitionBoost.start(m_ovrSubmissionDevice.Get());
                            }
#endif
                        }
                    }
                    priorNativeFence = currentNativeFence;
                }
                if (transaction.ticket.token) {
                    if (deferredReal && hasDepth) {
                        // This group's P context never touched that depth.
                        // Free its private write reservation without rotating
                        // the visible SDK chain or touching the retained pair.
                        std::unique_lock retirementLease(m_fgContextMutex);
                        auto& depth = m_fgDepthDelivery[transaction.ticket.bank];
                        m_deliveryTransport->discardUncopiedFgDepth(depth);
                        depth = {};
                    }
                    const auto deadline = std::chrono::steady_clock::now() + 10s;
                    const auto retirementSerial = transaction.ticket.current_serial;
                    HRESULT result;
                    do {
                        HANDLE completionEvent{};
                        HRESULT waitResult = S_OK;
                        {
                            std::unique_lock retirementLease(m_fgContextMutex);
                            result = m_frameGeneration->retire(transaction);
                            if (result == VDXRFG_E_BUSY) {
                                waitResult = m_frameGeneration->prepareRetirementWait(transaction, completionEvent);
                                if (waitResult == S_OK) {
                                    // Completion can race the first retirement
                                    // attempt. Retry immediately, before treating
                                    // BUSY as an opaque module/private hold.
                                    result = m_frameGeneration->retire(transaction);
                                }
                            }
                        }
                        if (result != VDXRFG_E_BUSY) {
                            break;
                        }
                        const auto waitEnter = timingNow(traceGroup);
                        if (waitResult == VDXRFG_E_BUSY) {
                            CHECK_MSG(completionEvent, "Missing FG retirement completion event");
                            while (true) {
                                const auto waited = WaitForSingleObject(completionEvent, 5);
                                CHECK_MSG(waited == WAIT_OBJECT_0 || waited == WAIT_TIMEOUT,
                                          "FG retirement event wait failed");
                                if (waited == WAIT_OBJECT_0) {
                                    break;
                                }
                                // Timeout observes only cancellation/deadline.
                                // Recheck GPU readiness after an actual wake.
                                std::unique_lock lock(m_asyncSubmissionMutex);
                                CHECK_MSG(!m_terminateAsyncThread, "FG retirement completion is stopping");
                                CHECK_MSG(std::chrono::steady_clock::now() < deadline,
                                          "FG retirement completion timed out");
                            }
                        } else {
                            CHECK_HRCMD(waitResult);
                            // An optional module/private observer can retain a
                            // ticket after both public fences are complete. It
                            // exposes no completion fence; keep its bounded,
                            // cancellation-aware compatibility retry.
                            std::unique_lock lock(m_asyncSubmissionMutex);
                            m_asyncSubmissionCondVar.wait_for(lock, 1ms, [&] { return m_terminateAsyncThread; });
                            CHECK_MSG(!m_terminateAsyncThread, "FG private retirement is stopping");
                        }
                        if (traceGroup) {
                            TraceLoggingWrite(g_traceProvider,
                                              "FG_RetirementWait",
                                              TLArg(retirementSerial, "Serial"),
                                              TLArg(waitResult == VDXRFG_E_BUSY, "GpuCompletion"),
                                              TLArg(waitEnter, "WaitEnter"),
                                              TLArg(timingNow(true), "WaitReturn"));
                        }
                    } while (std::chrono::steady_clock::now() < deadline);
                    CHECK_HRCMD(result);
                    // The consumer fence covers both B and its earlier depth
                    // copy. Merely returning from SDK End cannot qualify them.
                    if (completedStereo.serial) {
                        retainedStereo = completedStereo;
                    } else if (repeatedStereo) {
                        retainedStereo.throughSerial = retirementSerial;
                    } else {
                        retainedStereo = {};
                    }
                }
                ownedLayers.clear();
                {
                    std::unique_lock lock(m_asyncSubmissionMutex);
                    afterNativeGroup = reservation.autoMode == 1 && matchingReservation && cycles == 1 &&
                                       reservation.shouldRender && sourceSerial && !hasGpuOutput;
                    m_fgActiveSubmission = m_fgActiveOwnedPixels = false;
                    if (m_fgProducerFenceEvent)
                        CHECK_MSG(SetEvent(m_fgProducerFenceEvent.get()), "FG producer retirement wake failed");
                    // An ordinary input already holds admission closed while active.
                    // Keep it closed until the next native Begin publishes capacity.
                    m_asyncSubmissionReady =
                        m_layersForAsyncSubmission.empty() && !(afterNativeGroup && m_autoFgNextMode.load() == 1);
                    m_asyncSubmissionCondVar.notify_all();
                }
            }
        } catch (...) {
            std::unique_lock lock(m_asyncSubmissionMutex);
            // A pending group may already be published: retain both owners.
            m_fgFailedTransaction = std::move(transaction);
            m_fgFailedLayers.swap(ownedLayers);
            if (!m_asyncSubmissionError)
                m_asyncSubmissionError = std::current_exception();
            m_asyncSubmissionReady = false;
            m_asyncSubmissionCondVar.notify_all();
        }
    }

    void OpenXrRuntime::noteFrameGenerationPresentationMiss() noexcept {
        // Presentation lateness does not invalidate captured source pixels.
        // Keep native recovery separate; the next pair must still pass all
        // epoch, projection, appearance and actual-endpoint cadence checks.
        m_fgTimelineReanchor = true;
    }

    void OpenXrRuntime::lockFrameGenerationProducerContext(std::unique_lock<std::mutex>& contextLease) {
        {
            std::unique_lock lock(m_asyncSubmissionMutex);
            m_fgProducerContextWaiting = true;
        }
        // No state lock may span context acquisition. Always withdraw intent,
        // including a failed acquisition or restoration during unwinding.
        auto clearRequest = MakeScopeGuard([&] {
            std::unique_lock lock(m_asyncSubmissionMutex);
            m_fgProducerContextWaiting = false;
            m_asyncSubmissionCondVar.notify_all();
        });
        contextLease.lock();
    }

    // A captured ticket has independently packed inputs. An ordinary
    // delivery still owns the source until its worker finishes using it.
    void OpenXrRuntime::waitForFrameGenerationSourceOwnership(std::unique_lock<std::mutex>& frameLock) {
        std::unique_lock lock(m_asyncSubmissionMutex);
        const auto ready = [&] {
            return m_terminateAsyncThread || m_asyncSubmissionError ||
                   ((!m_fgActiveSubmission || m_fgActiveOwnedPixels) &&
                    (m_layersForAsyncSubmission.empty() || m_fgTransactionForSubmission.ticket.token));
        };
        bool frameReleased{};
        if (!ready()) {
            frameLock.unlock();
            frameReleased = true;
            m_asyncSubmissionCondVar.wait(lock, ready);
        }
        const auto error = m_asyncSubmissionError;
        const bool stopping = m_terminateAsyncThread;
        lock.unlock();
        if (frameReleased)
            frameLock.lock();
        if (error)
            std::rethrow_exception(error);
        CHECK_MSG(!stopping, "Frame-generation source ownership is stopping");
    }

    void OpenXrRuntime::waitForFrameGenerationCapacity() {
        std::unique_lock lock(m_asyncSubmissionMutex);
        m_asyncSubmissionCondVar.wait(lock, [&] {
            return m_terminateAsyncThread || m_asyncSubmissionError ||
                   (m_asyncSubmissionReady && (!m_fgActiveSubmission || m_fgActiveOwnedPixels));
        });
        if (m_asyncSubmissionError) {
            std::rethrow_exception(m_asyncSubmissionError);
        }
        CHECK_MSG(!m_terminateAsyncThread, "Frame-generation submission is stopping");
    }
} // namespace virtualdesktop_openxr

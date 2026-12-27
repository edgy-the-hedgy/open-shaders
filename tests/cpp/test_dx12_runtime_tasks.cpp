#include "Features/NativeRays/RadianceHistoryPolicy.h"
#include "Features/NativeRays/SamplingPolicy.h"
#include "Features/NativeRays/RadianceCachePolicy.h"
#include "Features/NativeMaterials/MaterialBindings.h"
#include "Features/NativeRays/LightGrid.h"
#include "../../package/Shaders/Common/NativeGeometryMasks.hlsli"
#include "../../package/Shaders/Common/NativeGeometryABI.hlsli"
#include "../../package/Shaders/Common/NativePrimaryVisibilityABI.hlsli"
#include "../../package/Shaders/Common/NativeParallaxStability.hlsli"
#include "Features/DX12/NativeProjectionPolicy.h"
#include "Features/NativeGeometry/NativeGeometryData.h"
#include "../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "Features/DX12/AccelerationBatchPolicy.h"
#include "Features/DX12/AdaptiveWorkloadBudget.h"
#include "Features/DX12/AlphaBakePolicy.h"
#include "Features/DX12/CharacterTopologyPolicy.h"
#include "Features/NativeGeometry/CharacterReconciliation.h"
#include "Features/NativeGeometry/NativePlacementPolicy.h"
#include "Features/DX12/DX12ControlMode.h"
#include "Features/DX12/IlluminationSettings.h"
#include "Features/NativeComposite/EffectBlend.h"
#include "Features/NativeComposite/NativeCompositeTypes.h"
#include "Features/DX12/NativeCameraPolicy.h"
#include "Features/DX12/DX12FenceRetirementPolicy.h"
#include "Features/DX12/DX12TaskScheduler.h"
#include "Features/DX12/FullShadowLightConsolidation.h"
#include "Features/DX12/GeometryEquivalencePolicy.h"
#include "Features/DX12/HeldGeometryPolicy.h"
#include "Features/DX12/NativeCasterSource.h"
#include "Features/DX12/NativeLightPublication.h"
#include "Features/DX12/NativeWorldClusterPolicy.h"
#include "Features/DX12/SpatialGrid.h"
#include "Features/DX12/TilePreparationPolicy.h"
#include "Features/NativeLLF/NativeLightDeliveryPolicy.h"
#include "Features/NativeTextures/TextureSourcePolicy.h"
#include "Features/NativeLLF/NativeLightMetadataPolicy.h"
#include "Features/NativeLLF/NativeLightSpatialPolicy.h"
#include "Utils/ParticleLightMath.h"

#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <vector>

namespace
{
	constexpr int64_t kTestClockFrequency = 1'000'000'000;

	int64_t TestClock()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch())
		    .count();
	}
}

TEST_CASE("NativeComposite rejects old frames and invalidates resource generations", "[dx12][composite]")
{
	using namespace NativeComposite;
	FrameTracker tracker;
	const auto generation = tracker.Generation();
	CHECK(tracker.CanPublish({ 10, generation }));
	CHECK(tracker.Enter(10));
	CHECK_FALSE(tracker.Enter(10));
	CHECK_FALSE(tracker.CanPublish({ 10, generation }));
	CHECK_FALSE(tracker.CanPublish({ 9, generation }));
	CHECK(tracker.CanPublish({ 11, generation }));
	tracker.Invalidate();
	CHECK_FALSE(tracker.CanPublish({ 11, generation }));
	CHECK(tracker.CanPublish({ 11, tracker.Generation() }));
	CHECK(tracker.Enter(11));
}

TEST_CASE("NativeComposite frame ordering survives engine counter wrap", "[dx12][composite]")
{
	using namespace NativeComposite;
	FrameTracker tracker;
	CHECK(tracker.Enter(UINT32_MAX));
	CHECK(tracker.CanPublish({ 0, tracker.Generation() }));
	CHECK(tracker.Enter(0));
	CHECK_FALSE(tracker.Enter(UINT32_MAX));
}

TEST_CASE("NativeComposite publication validity is independent of pixel values", "[dx12][composite]")
{
	using namespace NativeComposite;
	const FrameIdentity frame{ 12, 4 };
	CHECK(ClassifyOutput(frame, frame, true, false, 0, 0) == OutputState::Ready);
	CHECK(ClassifyOutput(frame, frame, true, true, 5, 6) == OutputState::Pending);
	CHECK(ClassifyOutput(frame, frame, true, true, 6, 6) == OutputState::Ready);
	CHECK(ClassifyOutput(frame, frame, true, true, UINT64_MAX, 6) == OutputState::Invalidated);
	CHECK(ClassifyOutput(frame, frame, false, false, 0, 0) == OutputState::Unavailable);
	CHECK(ClassifyOutput({ 11, 4 }, frame, true, false, 0, 0) == OutputState::Invalidated);
	CHECK(ClassifyOutput({ 12, 3 }, frame, true, false, 0, 0) == OutputState::Invalidated);
}

TEST_CASE("Baseline effects preserve authored RGB blending and accumulate background transmittance", "[dx12][composite][effects]")
{
	const auto check = [](D3D11_BLEND src, D3D11_BLEND dst, D3D11_BLEND transmittance, D3D11_BLEND_OP op = D3D11_BLEND_OP_ADD) {
		CAPTURE(src, dst, op);
		const D3D11_RENDER_TARGET_BLEND_DESC source{ TRUE, src, dst, op,
			D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_SUBTRACT,
			D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_BLUE };
		const auto blend = NativeComposite::EffectBlend(source);
		CHECK(blend.BlendEnable);
		CHECK(blend.SrcBlend == src);
		CHECK(blend.DestBlend == dst);
		CHECK(blend.BlendOp == op);
		CHECK(blend.SrcBlendAlpha == D3D11_BLEND_ZERO);
		CHECK(blend.DestBlendAlpha == transmittance);
		CHECK(blend.BlendOpAlpha == D3D11_BLEND_OP_ADD);
		CHECK(blend.RenderTargetWriteMask == (source.RenderTargetWriteMask | D3D11_COLOR_WRITE_ENABLE_ALPHA));
	};
	check(D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA);
	check(D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA);
	check(D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_SRC_ALPHA);
	check(D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_ONE);
	check(D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_REV_SUBTRACT);
	check(D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ZERO, D3D11_BLEND_ONE);
	check(D3D11_BLEND_ZERO, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_ONE);
	check(D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR);
}

TEST_CASE("Opaque effects replace the background and masked draws leave it alone", "[dx12][composite][effects]")
{
	D3D11_RENDER_TARGET_BLEND_DESC source{ FALSE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_SUBTRACT,
		D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MAX, D3D11_COLOR_WRITE_ENABLE_ALL };
	const auto opaque = NativeComposite::EffectBlend(source);
	CHECK(opaque.BlendEnable);
	CHECK(opaque.SrcBlend == D3D11_BLEND_ONE);
	CHECK(opaque.DestBlend == D3D11_BLEND_ZERO);
	CHECK(opaque.BlendOp == D3D11_BLEND_OP_ADD);
	CHECK(opaque.SrcBlendAlpha == D3D11_BLEND_ZERO);
	CHECK(opaque.DestBlendAlpha == D3D11_BLEND_ZERO);
	CHECK(opaque.BlendOpAlpha == D3D11_BLEND_OP_ADD);
	CHECK(opaque.RenderTargetWriteMask == D3D11_COLOR_WRITE_ENABLE_ALL);

	source.RenderTargetWriteMask = 0;
	CHECK(NativeComposite::EffectBlend(source).RenderTargetWriteMask == 0);
	source.BlendEnable = TRUE;
	source.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
	CHECK(NativeComposite::EffectBlend(source).RenderTargetWriteMask == 0);
}

TEST_CASE("Renderer mode preserves the master gate and legacy RT Shadows default", "[dx12][mode]")
{
	using namespace DX12Native;
	CHECK(PreferredRendererMode("") == RendererMode::RTShadows);
	CHECK(PreferredRendererMode("invalid") == RendererMode::RTShadows);
	CHECK(PreferredRendererMode("off") == RendererMode::RTShadows);
	CHECK(PreferredRendererMode("rt_shadows") == RendererMode::RTShadows);
	CHECK(PreferredRendererMode("full_native") == RendererMode::FullNative);
	CHECK(PreferredRendererMode("raytraced_illumination") == RendererMode::RaytracedIllumination);
	CHECK(PreferredRendererMode(RendererModeName(RendererMode::FullNative)) == RendererMode::FullNative);
	CHECK(PreferredRendererMode(RendererModeName(RendererMode::RaytracedIllumination)) == RendererMode::RaytracedIllumination);
	CHECK(ResolveRendererMode(false, RendererMode::RTShadows) == RendererMode::Off);
	CHECK(ResolveRendererMode(false, RendererMode::RaytracedIllumination) == RendererMode::Off);
	CHECK(ResolveRendererMode(false, RendererMode::FullNative) == RendererMode::Off);
	CHECK(ResolveRendererMode(true, RendererMode::RTShadows) == RendererMode::RTShadows);
	CHECK(ResolveRendererMode(true, RendererMode::RaytracedIllumination) == RendererMode::RaytracedIllumination);
	CHECK(ResolveRendererMode(true, RendererMode::FullNative) == RendererMode::FullNative);
}

TEST_CASE("Native camera history rejects scene and resolution changes", "[dx12][camera]")
{
	using namespace DX12Native;
	using NativeComposite::Extent;
	const Extent extent{ 1920, 1080 };
	CHECK(CameraHistoryCompatible({ 7, 2 }, { 8, 2 }, extent, extent, false));
	CHECK(CameraHistoryCompatible({ UINT32_MAX, 2 }, { 0, 2 }, extent, extent, false));
	CHECK_FALSE(CameraHistoryCompatible({ 7, 2 }, { 8, 3 }, extent, extent, false));
	CHECK_FALSE(CameraHistoryCompatible({ 7, 2 }, { 9, 2 }, extent, extent, false));
	CHECK_FALSE(CameraHistoryCompatible({ 7, 2 }, { 8, 2 }, extent, { 1280, 720 }, false));
	CHECK_FALSE(CameraHistoryCompatible({ 7, 2 }, { 8, 2 }, extent, extent, true));
}

TEST_CASE("Renderer execution policy isolates legacy shadow work", "[dx12][mode]")
{
	using namespace DX12Native;
	const auto off = RendererPolicy(RendererMode::Off);
	const auto shadows = RendererPolicy(RendererMode::RTShadows);
	const auto illumination = RendererPolicy(RendererMode::RaytracedIllumination);
	const auto full = RendererPolicy(RendererMode::FullNative);
	CHECK_FALSE(off.nativeInfrastructure);
	CHECK_FALSE(off.legacyShadows);
	CHECK_FALSE(off.raytracedIllumination);
	CHECK_FALSE(off.fullNative);
	CHECK(shadows.nativeCamera);
	CHECK(shadows.nativeGeometry);
	CHECK(shadows.nativeLightSourcing);
	CHECK(shadows.rasterLightDelivery);
	CHECK(shadows.legacyShadows);
	CHECK_FALSE(shadows.raytracedIllumination);
	CHECK_FALSE(shadows.fullNative);
	CHECK(illumination.nativeInfrastructure);
	CHECK(illumination.nativeCamera);
	CHECK(illumination.nativeGeometry);
	CHECK(illumination.nativeLightSourcing);
	CHECK(illumination.rasterLightDelivery);
	CHECK(illumination.legacyShadows);
	CHECK(illumination.raytracedIllumination);
	CHECK_FALSE(illumination.fullNative);
	CHECK(full.nativeCamera);
	CHECK(full.nativeGeometry);
	CHECK(full.nativeLightSourcing);
	CHECK_FALSE(full.rasterLightDelivery);
	CHECK_FALSE(full.legacyShadows);
	CHECK_FALSE(full.raytracedIllumination);
	CHECK(full.fullNative);
}

TEST_CASE("Only Raytraced Illumination and Full Native replace the baseline GI and cubemap passes", "[dx12][mode]")
{
	using namespace DX12Native;
	for (const std::string_view name : { "DX12", "Upscaling", "HDRDisplay", "TruePBR", "ReverseZ", "LightLimitFix", "ScreenSpaceGI", "DynamicCubemaps", "WaterEffects", "PostProcessing", "NewFeature" }) {
		CHECK_FALSE(SuppressesBaselineFeature(RendererMode::Off, name));
		CHECK_FALSE(SuppressesBaselineFeature(RendererMode::RTShadows, name));
		CHECK(SuppressesBaselineFeature(RendererMode::RaytracedIllumination, name) == (name == "ScreenSpaceGI" || name == "DynamicCubemaps"));
		CHECK(SuppressesBaselineFeature(RendererMode::FullNative, name) == (name != "DX12" && name != "Upscaling" && name != "HDRDisplay"));
		CHECK(RequiresUpscaling(RendererMode::FullNative, name) == (name == "Upscaling"));
		CHECK_FALSE(RequiresUpscaling(RendererMode::Off, name));
		CHECK_FALSE(RequiresUpscaling(RendererMode::RTShadows, name));
		CHECK_FALSE(RequiresUpscaling(RendererMode::RaytracedIllumination, name));
	}
}

TEST_CASE("Renderer mode remains boot-latched when the next-boot choice changes", "[dx12][mode]")
{
	using namespace DX12Native;
	RendererModeSettings settings;
	Util::Settings::BootSnapshot<RendererModeSettings> boot{ kRendererRestartFields };
	boot.LatchIfNeeded(settings);
	settings.mode = RendererMode::RaytracedIllumination;
	boot.LatchIfNeeded(settings);
	CHECK_FALSE(RendererPolicy(boot.Boot(&RendererModeSettings::mode)).raytracedIllumination);
	CHECK(boot.HasPendingChange(settings, &RendererModeSettings::mode));
	settings.mode = RendererMode::FullNative;
	boot.LatchIfNeeded(settings);
	CHECK(boot.Boot(&RendererModeSettings::mode) == RendererMode::RTShadows);
	CHECK(boot.HasPendingChange(settings, &RendererModeSettings::mode));
	settings.mode = RendererMode::RTShadows;
	CHECK_FALSE(boot.HasPendingChange(settings, &RendererModeSettings::mode));
}

TEST_CASE("Raytraced Illumination loads independent GI and reflection settings", "[dx12][illumination]")
{
	using DX12::IlluminationSettings;
	using nlohmann::json;
	const auto defaults = json::object().value("RaytracedIllumination", IlluminationSettings{});
	CHECK(defaults.enableGI);
	CHECK(defaults.enableReflections);
	CHECK(defaults.waterReflections);
	CHECK(defaults.offscreenGI);
	CHECK(defaults.offscreenReflections);
	CHECK(defaults.secondaryShadows);
	CHECK(defaults.giDistance == defaults.kDefaultDistance);
	CHECK(defaults.reflectionDistance == defaults.kDefaultDistance);

	const json profile{ { "enableGI", false }, { "enableReflections", true }, { "waterReflections", false },
		{ "offscreenGI", true }, { "offscreenReflections", false }, { "secondaryShadows", false },
		{ "giStrength", 0.5f }, { "reflectionStrength", 1.5f }, { "giDistance", 4096.0f },
		{ "reflectionDistance", 16384.0f }, { "maxRoughness", 0.75f } };
	const auto values = profile.get<IlluminationSettings>();
	CHECK(json(values).get<IlluminationSettings>() == values);
	CHECK(values.giTrace == DX12::IlluminationTrace{});
	CHECK(values.reflectionTrace == DX12::IlluminationTrace{});
	CHECK_FALSE(json(values).contains("waterTrace"));
	CHECK_FALSE(values.enableGI);
	CHECK(values.enableReflections);
	CHECK(values.giStrength == 0.5f);
	CHECK(values.reflectionDistance == 16384.0f);
}

TEST_CASE("Illumination assigns independent secondary backends and reconstruction", "[dx12][illumination]")
{
	using namespace DX12Native;
	DX12::IlluminationSettings settings;
	settings.giTrace = { false, true, true };
	settings.reflectionTrace = { true, false, true };
	CHECK(nlohmann::json(settings).get<DX12::IlluminationSettings>() == settings);
	const DX12::IlluminationPlan mixed(settings);
	CHECK(mixed.InlineOutputs() == kHitGI);
	CHECK(mixed.PipelineOutputs() == kHitReflection);
	CHECK(mixed.checker == kHitGI);
	CHECK(mixed.regeneration == (kHitGI | kHitReflection));

	settings.enableGI = false;
	settings.waterReflections = false;
	const DX12::IlluminationPlan single(settings);
	CHECK(single.active == kHitReflection);
	CHECK(single.PipelineOutputs() == kHitSignals);
	CHECK(single.InlineOutputs() == 0);
	CHECK(single.checker == 0);
	CHECK(single.regeneration == kHitReflection);
	settings.reflectionStrength = 0;
	const DX12::IlluminationPlan clear(settings);
	CHECK(clear.active == 0);
	CHECK(clear.InlineOutputs() == kHitSignals);
	CHECK(clear.PipelineOutputs() == 0);
	CHECK(clear.regeneration == 0);
}

TEST_CASE("Ambient occlusion shares the diffuse path without enabling unwanted radiance", "[dx12][illumination]")
{
	using namespace DX12Native;
	DX12::IlluminationSettings settings;
	settings.enableGI = settings.enableReflections = false;
	settings.giTrace = { true, true, true, true };
	CHECK(settings.OcclusionFlags() == 0);
	settings.occlusion = DX12::AmbientOcclusion::ScreenSpace;
	CHECK((settings.OcclusionFlags() & kHitScreenAO) != 0);
	CHECK(DX12::IlluminationPlan(settings).active == 0);
	settings.occlusion = DX12::AmbientOcclusion::RayTraced;
	CHECK(nlohmann::json(settings).get<DX12::IlluminationSettings>() == settings);
	CHECK_FALSE(settings.TraceGI());
	CHECK(settings.TraceAO());
	const auto flags = settings.OcclusionFlags();
	CHECK((flags & (kHitRayAO | kHitScreenAO | kHitSignals)) == kHitRayAO);
	CHECK(((flags >> kHitAORadiusShift) & kHitAOQuantization) == 64);
	CHECK((flags >> kHitAOStrengthShift) == 191);
	const DX12::IlluminationPlan ao(settings);
	CHECK(ao.active == kHitGI);
	CHECK(ao.pipeline == kHitGI);
	CHECK(ao.checker == kHitGI);
	CHECK(ao.regeneration == 0);
	CHECK(ao.denoise == kHitGI);
	settings.enableGI = true;
	const DX12::IlluminationPlan shared(settings);
	CHECK(shared.active == kHitGI);
	CHECK(shared.regeneration == kHitGI);
	CHECK(shared.DenoiseOutputs(kHitGI, settings.TraceAO()) == kHitGI);
	settings.giStrength = 0;
	CHECK_FALSE(settings.TraceGI());
	settings.aoStrength = 0;
	CHECK(settings.OcclusionFlags() == 0);
	CHECK(DX12::IlluminationPlan(settings).active == 0);
}

TEST_CASE("Illumination denoising honors per-signal provider successes and old profiles", "[dx12][illumination]")
{
	using namespace DX12Native;
	const nlohmann::json legacy{ { "giTrace", { { "rayRegeneration", true } } },
		{ "reflectionTrace", { { "rayRegeneration", true }, { "denoise", 1 } } },
		{ "occlusion", 42 }, { "aoStrength", -1 }, { "aoRadius", 500 } };
	auto settings = legacy.get<DX12::IlluminationSettings>();
	CHECK(settings.occlusion == DX12::AmbientOcclusion::Off);
	CHECK(settings.aoRadius == settings.kAORadius.maximum);
	CHECK(settings.aoStrength == 0);
	const DX12::IlluminationPlan plan(settings);
	CHECK(plan.regeneration == kHitSignals);
	for (uint32_t success = 0; success <= kHitSignals; ++success) {
		CHECK(plan.DenoiseOutputs(success, false) == (kHitSignals & ~success));
		CHECK(plan.DenoiseOutputs(success, true) == ((kHitSignals & ~success) | kHitGI));
	}
	settings.giTrace.denoise = false;
	CHECK(nlohmann::json(settings).get<DX12::IlluminationSettings>() == settings);
	CHECK(DX12::IlluminationPlan(settings).DenoiseOutputs(0, true) == kHitReflection);
	settings.reflectionTrace.denoise = false;
	CHECK(DX12::IlluminationPlan(settings).denoise == 0);
}

TEST_CASE("Illumination never overlaps output ownership across dispatches", "[dx12][illumination]")
{
	using namespace DX12Native;
	for (uint32_t mask = 0; mask <= kHitSignals; ++mask) {
		DX12::IlluminationSettings settings;
		settings.giTrace.pipeline = (mask & kHitGI) != 0;
		settings.reflectionTrace.pipeline = (mask & kHitReflection) != 0;
		const DX12::IlluminationPlan plan(settings);
		CHECK(plan.PipelineOutputs() == mask);
		CHECK((plan.PipelineOutputs() & plan.InlineOutputs()) == 0);
		CHECK((plan.PipelineOutputs() | plan.InlineOutputs()) == kHitSignals);
	}
	const nlohmann::json invalid{ { "giTrace", { { "pipeline", "false" }, { "checkerboard", true } } }, { "waterTrace", nullptr } };
	const auto settings = invalid.get<DX12::IlluminationSettings>();
	CHECK_FALSE(settings.giTrace.pipeline);
	CHECK(settings.giTrace.checkerboard);
	CHECK(settings.reflectionTrace == DX12::IlluminationTrace{});
	const nlohmann::json oldProfile{ { "reflectionTrace", { { "checkerboard", true } } }, { "waterTrace", { { "pipeline", true } } } };
	const auto migrated = oldProfile.get<DX12::IlluminationSettings>();
	CHECK(migrated.reflectionTrace.checkerboard);
	CHECK_FALSE(migrated.reflectionTrace.pipeline);
	CHECK_FALSE(nlohmann::json(migrated).contains("waterTrace"));
}

TEST_CASE("Raytraced Illumination bounds numeric inputs and ignores malformed fields", "[dx12][illumination]")
{
	using DX12::IlluminationSettings;
	const nlohmann::json profile{ { "enableReflections", false }, { "waterReflections", "false" },
		{ "offscreenGI", false }, { "giStrength", -1 }, { "reflectionStrength", 100 },
		{ "giDistance", 1 }, { "reflectionDistance", 65536 }, { "maxRoughness", -1 } };
	const auto values = profile.get<IlluminationSettings>();
	CHECK_FALSE(values.enableReflections);
	CHECK_FALSE(values.offscreenGI);
	CHECK(values.waterReflections);
	CHECK(values.giStrength == values.kStrength.minimum);
	CHECK(values.reflectionStrength == values.kStrength.maximum);
	CHECK(values.giDistance == values.kDistance.minimum);
	CHECK(values.reflectionDistance == values.kDistance.maximum);
	CHECK(values.maxRoughness == values.kRoughness.minimum);
	const nlohmann::json invalid{ { "giStrength", std::numeric_limits<float>::infinity() }, { "maxRoughness", nullptr } };
	CHECK(invalid.get<IlluminationSettings>().giStrength == IlluminationSettings{}.giStrength);
	CHECK(invalid.get<IlluminationSettings>().maxRoughness == IlluminationSettings{}.maxRoughness);
}

TEST_CASE("Native worker capacity rounds fifty percent upward", "[dx12][runtime-task]")
{
	using DX12::TaskWorkerCount;
	CHECK(TaskWorkerCount(0) == 1);
	CHECK(TaskWorkerCount(1) == 1);
	CHECK(TaskWorkerCount(3) == 2);
	CHECK(TaskWorkerCount(4) == 2);
	CHECK(TaskWorkerCount(5) == 3);
	CHECK(TaskWorkerCount(6) == 3);
	CHECK(TaskWorkerCount(8) == 4);
	CHECK(TaskWorkerCount(12) == 6);
	CHECK(TaskWorkerCount(16) == 8);
	CHECK(TaskWorkerCount(24) == 12);
	CHECK(TaskWorkerCount(32) == 16);
	CHECK(TaskWorkerCount(0, true) == 1);
	CHECK(TaskWorkerCount(3, true) == 3);
	CHECK(TaskWorkerCount(4, true) == 3);
	CHECK(TaskWorkerCount(8, true) == 6);
	CHECK(TaskWorkerCount(12, true) == 9);
	CHECK(TaskWorkerCount(16, true) == 12);
	CHECK(TaskWorkerCount(24, true) == 18);
	CHECK(TaskWorkerCount(32, true) == 24);
	CHECK(DX12::PreparationWorkerAcceptsRequest(5, 0));
	CHECK(DX12::PreparationWorkerAcceptsRequest(5, 4));
	CHECK_FALSE(DX12::PreparationWorkerAcceptsRequest(5, 5));
}

TEST_CASE("Whole interiors use enumeration and memory rather than spatial or light limits", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(CanConsolidateInterior(true, true, false));
	CHECK_FALSE(CanConsolidateInterior(false, true, false));
	CHECK_FALSE(CanConsolidateInterior(true, false, false));
	CHECK_FALSE(CanConsolidateInterior(true, true, true));
	CHECK(ClassifyTilePreparation(true, true, false, true) == TilePreparationOutcome::Partial);
	CHECK_FALSE(ConsolidationHeadroomImproved(109, 100));
	CHECK(ConsolidationHeadroomImproved(110, 100));
	CHECK(ConsolidationHeadroomImproved(1, 0));
	CHECK_FALSE(ConsolidationHeadroomImproved(0, 0));
}

TEST_CASE("Runtime geometry uses the pool while queue backpressure scales with capacity", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(TaskLaneLimit(TaskLane::RuntimeGeometry, 8) == 8);
	CHECK(TaskLaneLimit(TaskLane::SceneModel, 8) == 1);
	CHECK(TaskLaneLimit(TaskLane::CharacterPrepare, 8) == 1);
	CHECK(TaskLaneQueueLimit(TaskLane::CharacterPrepare, 8) == 2);
	CHECK(TaskLaneQueueLimit(TaskLane::RuntimeGeometry, 2) == 8);
	CHECK(TaskLaneQueueLimit(TaskLane::RuntimeGeometry, 16) == 64);
}

TEST_CASE("Both execution modes reserve critical worker headroom and obey pressure", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(BackgroundTaskLimit(1, false, 1.0, true, false) == 1);
	CHECK(BackgroundTaskLimit(4, false, 0.0, false, false) == 2);
	CHECK(BackgroundTaskLimit(4, true, 0.0, false, false) == 4);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, false) == 7);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, true) == 7);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, false, 4) == 4);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, true, 4) == 6);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, false, 8) == 2);
	CHECK(BackgroundTaskLimit(8, false, 0.95, false, false) == 4);
	CHECK(BackgroundTaskLimit(8, true, 0.0, true, false) == 2);
	CHECK(BackgroundTaskLimit(8, false, 0.95, true, true) == 2);
	CHECK(IsBackgroundTask(TaskLane::RuntimeGeometry));
	CHECK(IsBackgroundTask(TaskLane::ScenePrepare));
	CHECK(IsBackgroundTask(TaskLane::StaticGuide));
	CHECK_FALSE(IsBackgroundTask(TaskLane::Acceleration));
	CHECK_FALSE(IsBackgroundTask(TaskLane::SurfaceVisibility));
	CHECK_FALSE(IsBackgroundTask(TaskLane::CharacterPrepare));
}

TEST_CASE("Independent native producers execute concurrently", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(2, TestClock, kTestClockFrequency);
	std::mutex mutex;
	std::condition_variable cv;
	unsigned entered = 0;
	bool release = false;
	const auto task = [&] {
		std::unique_lock lock(mutex);
		++entered;
		cv.notify_all();
		cv.wait(lock, [&] { return release; });
	};
	const bool first = scheduler.TrySubmit(TaskLane::Acceleration, task);
	const bool second = scheduler.TrySubmit(TaskLane::Grouping, task);
	bool concurrent = false;
	{
		std::unique_lock lock(mutex);
		concurrent = cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered == 2; });
		release = true;
	}
	cv.notify_all();
	scheduler.Close();
	CHECK(first);
	CHECK(second);
	CHECK(concurrent);
	CHECK(scheduler.Snapshot().peakActive == 2);
	CHECK_FALSE(scheduler.TrySubmit(TaskLane::Acceleration, [] {}));
}

TEST_CASE("Serial model acquisition cannot occupy other native slots", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(2, TestClock, kTestClockFrequency);
	std::mutex mutex;
	std::condition_variable cv;
	bool entered = false, release = false, independent = false;
	std::atomic<unsigned> modelActive{ 0 }, overlap{ 0 }, completed{ 0 };
	const bool first = scheduler.TrySubmit(TaskLane::SceneModel, [&] {
		modelActive.fetch_add(1);
		{
			std::unique_lock lock(mutex);
			entered = true;
			cv.notify_all();
			cv.wait(lock, [&] { return release; });
		}
		modelActive.fetch_sub(1);
		completed.fetch_add(1);
	});
	const bool second = scheduler.TrySubmit(TaskLane::SceneModel, [&] {
		if (modelActive.fetch_add(1) != 0)
			overlap.fetch_add(1);
		modelActive.fetch_sub(1);
		completed.fetch_add(1);
	});
	const bool third = scheduler.TrySubmit(TaskLane::Clusters, [&] {
		std::scoped_lock lock(mutex);
		independent = true;
		cv.notify_all();
	});
	bool progressed = false;
	{
		std::unique_lock lock(mutex);
		progressed = cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered && independent; });
		release = true;
	}
	cv.notify_all();
	scheduler.Close();
	CHECK(first);
	CHECK(second);
	CHECK(third);
	CHECK(progressed);
	CHECK(overlap.load() == 0);
	CHECK(completed.load() == 2);
}

TEST_CASE("Native scheduler bounds admission and drains accepted tasks", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(1, TestClock, kTestClockFrequency);
	std::mutex mutex;
	std::condition_variable cv;
	bool release = false, entered = false;
	std::atomic<size_t> completed{ 0 };
	const bool first = scheduler.TrySubmit(TaskLane::ScenePrepare, [&] {
		std::unique_lock lock(mutex);
		entered = true;
		cv.notify_all();
		cv.wait(lock, [&] { return release; });
	});
	bool started = false;
	{
		std::unique_lock lock(mutex);
		started = cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered; });
	}
	const auto limit = TaskLaneQueueLimit(TaskLane::Grouping);
	size_t admitted = 0;
	for (size_t i = 0; i < limit; ++i)
		admitted += scheduler.TrySubmit(TaskLane::Grouping, [&] { ++completed; });
	const bool overflow = scheduler.TrySubmit(TaskLane::Grouping, [] {});
	{
		std::scoped_lock lock(mutex);
		release = true;
	}
	cv.notify_all();
	scheduler.Close();
	CHECK(first);
	CHECK(started);
	CHECK(admitted == limit);
	CHECK_FALSE(overflow);
	CHECK(completed.load() == limit);
	CHECK(scheduler.Snapshot().lanes[static_cast<size_t>(TaskLane::Grouping)].rejected == 1);
}

TEST_CASE("A native continuation does not require an additional waiting worker", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(1, TestClock, kTestClockFrequency);
	std::mutex mutex;
	std::condition_variable cv;
	bool submitted = false, finished = false;
	const bool first = scheduler.TrySubmit(TaskLane::SceneDecode, [&] {
		const bool accepted = scheduler.TrySubmit(TaskLane::ScenePrepare, [&] {
			std::scoped_lock lock(mutex);
			finished = true;
			cv.notify_all();
		});
		std::scoped_lock lock(mutex);
		submitted = accepted;
	});
	bool progressed = false;
	{
		std::unique_lock lock(mutex);
		progressed = cv.wait_for(lock, std::chrono::seconds(2), [&] { return finished; });
	}
	scheduler.Close();
	CHECK(first);
	CHECK(submitted);
	CHECK(progressed);
}

TEST_CASE("Native task exceptions do not lose worker capacity", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(1, TestClock, kTestClockFrequency);
	std::atomic<bool> completed{ false };
	const bool failedTask = scheduler.TrySubmit(TaskLane::Grouping, [] { throw std::runtime_error("test failure"); });
	const bool nextTask = scheduler.TrySubmit(TaskLane::ScenePrepare, [&] { completed = true; });
	scheduler.Close();
	CHECK(failedTask);
	CHECK(nextTask);
	CHECK(completed.load());
	CHECK(scheduler.Snapshot().lanes[static_cast<size_t>(TaskLane::Grouping)].failed == 1);
}

TEST_CASE("GPU retirement requires a real completion or device removal", "[dx12][fence]")
{
	using DX12Native::FenceValueRetired;
	using DX12Native::kUntrackedFenceValue;

	CHECK(FenceValueRetired(false, 0, 0));
	CHECK_FALSE(FenceValueRetired(false, kUntrackedFenceValue, 1));
	CHECK_FALSE(FenceValueRetired(true, 4, 5));
	CHECK(FenceValueRetired(true, 5, 5));
	CHECK(FenceValueRetired(true, 6, 5));
	CHECK_FALSE(FenceValueRetired(true, kUntrackedFenceValue - 1, kUntrackedFenceValue));
	CHECK(FenceValueRetired(true, kUntrackedFenceValue, 5));
	CHECK(FenceValueRetired(true, kUntrackedFenceValue, kUntrackedFenceValue));
}

TEST_CASE("DX12 grid sizes and predictive ordering retain their existing contract", "[dx12][grid]")
{
	constexpr std::array<uint32_t, 7> expected{ 4096, 6144, 8192, 10240, 12288, 14336, 16384 };
	CHECK(DX12::kSubcellSizes == expected);
	CHECK(DX12::kGridCapacity == 9);
	CHECK(DX12::kPredictiveCapacity == 16);
	CHECK(DX12::kPredictiveSideCount == 12);

	const auto active = DX12::Neighborhood(1, DX12::kMinSubcellSize, -1.0, 0.0);
	const auto predictive = DX12::PredictiveNeighborhood(1, DX12::kMinSubcellSize, -1.0, 0.0);
	REQUIRE(active);
	REQUIRE(predictive);
	const auto center = active->front();
	CHECK(center.x == -1);
	CHECK(center.y == 0);
	for (size_t i = 0; i < predictive->size(); ++i) {
		const auto& tile = (*predictive)[i];
		const auto dx = std::abs(tile.x - center.x);
		const auto dy = std::abs(tile.y - center.y);
		CHECK(std::max(dx, dy) == 2);
		CHECK((dx == 2 && dy == 2) == (i >= DX12::kPredictiveSideCount));
		CHECK_FALSE(std::ranges::contains(*active, tile));
		CHECK(std::ranges::count(*predictive, tile) == 1);
	}
}

TEST_CASE("DX12 empty tile classification distinguishes failure from completed enumeration", "[dx12][resources]")
{
	using DX12::ClassifyTilePreparation;
	using DX12::TilePreparationOutcome;
	CHECK(ClassifyTilePreparation(true, true, true, false) == TilePreparationOutcome::Empty);
	CHECK(ClassifyTilePreparation(true, true, false, false) == TilePreparationOutcome::EmptyPartial);
	CHECK(ClassifyTilePreparation(true, false, false, false) == TilePreparationOutcome::Retry);
	CHECK(ClassifyTilePreparation(false, true, true, false) == TilePreparationOutcome::Retry);
	CHECK(ClassifyTilePreparation(true, true, false, true) == TilePreparationOutcome::Partial);
	CHECK(ClassifyTilePreparation(true, true, true, true) == TilePreparationOutcome::Ready);
}

TEST_CASE("Static guides skip receiver-only frames and filtered geometry", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK_FALSE(UseStaticShadowGuides(0u, true, 0xffu));
	CHECK_FALSE(UseStaticShadowGuides(1u, false, 0xffu));
	for (const auto mask : { 1u, 2u, 3u, 0x1ffu })
		CHECK_FALSE(UseStaticShadowGuides(1u, true, mask));
	CHECK(UseStaticShadowGuides(1u, true, 0xffu));
	CHECK(UseStaticShadowGuides(kMaxLightVisibilitySlots, true, 0xffu));
}

TEST_CASE("Packed native visibility bounds array capacity", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(ShadowVisibilityCount(0u) == 0u);
	CHECK(ShadowVisibilityCount(1u) == 1u);
	CHECK(ShadowVisibilityCount(4096u) == kMaxLightVisibilitySlots);
	CHECK(kRayTracedFade == 0.5f);
	CHECK(kNativeNearExclusionRadius == 16.0f);
	CHECK(kSurfaceVisibilityBits == 2u);
	CHECK(kSurfaceLightsPerWord == 16u);
	constexpr auto maxWords = kMaxLightVisibilitySlots / kSurfaceLightsPerWord;
	constexpr struct
	{
		uint32_t lights;
		uint32_t visibility;
		uint32_t withReceiver;
	} cases[]{
		{ 0u, 0u, 2u },
		{ 1u, 2u, 3u },
		{ 16u, 2u, 3u },
		{ 17u, 2u, 3u },
		{ 32u, 2u, 3u },
		{ 33u, 3u, 4u },
		{ kMaxLightVisibilitySlots, maxWords, maxWords + 1u }
	};
	for (const auto& test : cases) {
		CAPTURE(test.lights);
		CHECK(ShadowVisibilityCapacity(test.lights) == test.visibility);
		CHECK(ShadowVisibilityLayers(test.lights, false) == test.visibility);
		CHECK(ShadowVisibilityLayers(test.lights, true) == test.withReceiver);
	}
}

namespace
{
	struct ConsolidationLight
	{
		struct Vector
		{
			float x, y, z;
		};
		uint32_t referenceID = 0, flags = 0;
		Vector position{}, color{ 1, 1, 1 };
		float radius = 100, fade = 1, emitterRadius = 0, falloffExponent = 1;
		uint64_t runtimeIdentity = 0;
		uint32_t unifiedCount = 1;
	};
}

namespace
{
	DX12Native::FullShadowGrouping BuildTestGrouping(uint32_t unify, uint32_t exclude,
		std::vector<NativeLLF::SpatialPolicy::Source> prepared, std::vector<NativeLLF::SpatialPolicy::Source> runtime)
	{
		NativeLLF::SpatialPolicy::Signature signature;
		signature.settings = { unify, exclude };
		signature.prepared = std::move(prepared);
		signature.runtime = std::move(runtime);
		DX12Native::FullShadowGrouping grouping;
		bool groupingSet = false;
		for (const size_t shards : { 1u, 2u, 8u }) {
			NativeLLF::SpatialPolicy::ParallelGrouping parallel(signature, shards);
			parallel.BuildIndex(0);
			parallel.BuildIndex(1);
			parallel.FindAnchors(0, signature.runtime.size());
			for (size_t shard = 0; shard < shards; ++shard)
				parallel.Discover(shard);
			parallel.Finish();
			if (!groupingSet) {
				grouping = parallel.publication->grouping;
				groupingSet = true;
			} else {
				CHECK(parallel.publication->grouping.preparedRuntime == grouping.preparedRuntime);
				CHECK(parallel.publication->grouping.runtimeGroups == grouping.runtimeGroups);
			}
		}
		return grouping;
	}
}

TEST_CASE("Native grouping gives a runtime light to its nearest prepared anchor", "[dx12][shadow]")
{
	using Groups = std::vector<std::vector<size_t>>;
	const auto grouping = BuildTestGrouping(64, 128,
		{ { .position = { 0, 0, 0 }, .referenceID = 1 }, { .position = { 100, 0, 0 }, .referenceID = 2 },
			{ .position = { 10, 0, 0 }, .referenceID = 3, .spot = true } },
		{ { .position = { 40, 0, 0 }, .runtimeIdentity = 1 }, { .position = { 90, 0, 0 }, .runtimeIdentity = 2 },
			{ .position = { 5, 0, 0 }, .runtimeIdentity = 3, .spot = true }, { .position = { 1000, 0, 0 }, .runtimeIdentity = 4 },
			{ .position = { 50, 0, 0 }, .runtimeIdentity = 5 } });
	CHECK(grouping.preparedRuntime == Groups{ { 0, 4 }, { 1 }, {} });
	CHECK(grouping.runtimeGroups == Groups{ { 2 }, { 3 } });
	const auto unmerged = BuildTestGrouping(0, 0, { { .position = { 0, 0, 0 } } },
		{ { .position = { 1, 0, 0 }, .runtimeIdentity = 1 }, { .position = { 2, 0, 0 }, .runtimeIdentity = 2 } });
	CHECK(unmerged.preparedRuntime == Groups{ {} });
	CHECK(unmerged.runtimeGroups == Groups{ { 0 }, { 1 } });
	CHECK(DX12Native::SanitizeFullShadowRadius(63) == 64);
	CHECK(DX12Native::SanitizeFullShadowRadius(513) == 512);
}

TEST_CASE("Native grouping joins nearby runtime lights whatever their owner, in any order", "[dx12][shadow]")
{
	using Groups = std::vector<std::vector<size_t>>;
	std::vector<NativeLLF::SpatialPolicy::Source> runtime{ { .position = { 0, 0, 0 }, .referenceID = 7, .runtimeIdentity = 1 },
		{ .position = { 30, 0, 0 }, .referenceID = 8, .runtimeIdentity = 2 },
		{ .position = { 500, 0, 0 }, .referenceID = 7, .runtimeIdentity = 3 },
		{ .position = { 10, 0, 0 }, .referenceID = 7, .runtimeIdentity = 4, .spot = true } };
	const auto grouping = BuildTestGrouping(64, 0, {}, runtime);
	CHECK(grouping.runtimeGroups == Groups{ { 0, 1 }, { 2 }, { 3 } });
	std::ranges::reverse(runtime);
	auto reversed = BuildTestGrouping(64, 0, {}, runtime).runtimeGroups;
	for (auto& group : reversed) {
		for (auto& member : group) member = runtime.size() - 1 - member;
		std::ranges::sort(group);
	}
	std::ranges::sort(reversed);
	auto expected = grouping.runtimeGroups;
	std::ranges::sort(expected);
	CHECK(reversed == expected);
}

TEST_CASE("Native grouping keeps a carried light out of every group", "[dx12][shadow]")
{
	using Groups = std::vector<std::vector<size_t>>;
	const auto grouping = BuildTestGrouping(64, 128, { { .position = { 0, 0, 0 }, .referenceID = 1 } },
		{ { .position = { 10, 0, 0 }, .runtimeIdentity = 1, .carried = true }, { .position = { 300, 0, 0 }, .runtimeIdentity = 2 },
			{ .position = { 310, 0, 0 }, .runtimeIdentity = 3, .carried = true }, { .position = { 320, 0, 0 }, .runtimeIdentity = 4 } });
	CHECK(grouping.preparedRuntime == Groups{ {} });
	CHECK(grouping.runtimeGroups == Groups{ { 0 }, { 1, 3 }, { 2 } });
}

TEST_CASE("Native lights retain their portal membership across consolidation and room attachment", "[dx12][native-llf]")
{
	using Groups = std::vector<std::vector<size_t>>;
	using namespace NativeLLF::SpatialPolicy;
	Signature ready;
	ready.runtime = { { .runtimeIdentity = 1, .rooms = { 1 } }, { .runtimeIdentity = 2, .rooms = { 0, 0, 0, 1 } },
		{ .runtimeIdentity = 3, .rooms = { 1 } }, { .runtimeIdentity = 4 } };
	const auto grouped = BuildTestGrouping(64, 128, { { .referenceID = 5 } }, ready.runtime);
	CHECK(grouped.preparedRuntime == Groups{ { 3 } });
	CHECK(grouped.runtimeGroups == Groups{ { 0, 2 }, { 1 } });

	auto attached = ready;
	attached.frame = ready.frame + 1;
	attached.runtime.back().rooms[0] = 1;
	CHECK_FALSE(CanReuseGrouping(ready, attached, DX12Native::kDefaultLightObservationFrames));
}

TEST_CASE("Native room admission is retried when the engine attaches a room", "[dx12][native-llf]")
{
	using NativeLLF::Policy::AwaitingRoom;
	CHECK(AwaitingRoom(true, false, true, false, false));
	CHECK(AwaitingRoom(true, false, false, true, false));
	CHECK_FALSE(AwaitingRoom(true, false, true, true, true));
	CHECK_FALSE(AwaitingRoom(true, true, false, true, false));
	CHECK_FALSE(AwaitingRoom(false, false, false, false, false));
}

TEST_CASE("The equipped torch selects one valid emitter after a load", "[dx12][native-llf]")
{
	using NativeLLF::Policy::EquippedLights;
	const EquippedLights active{ 1, 2 }, loading{ 1, 2, true }, shared{ 1, 1 };
	CHECK_FALSE(active.Contains(0));
	CHECK_FALSE(active.Contains(3));
	CHECK(active.Contains(1));
	CHECK(active.Contains(2));
	CHECK(active.Select(true, true) == 1);
	CHECK(active.Select(false, true) == 2);
	CHECK(active.Select(true, false) == 1);
	CHECK(loading.Select(true, true) == 2);
	CHECK(loading.Select(true, false) == 1);
	CHECK(loading.Select(false, false) == 0);
	CHECK(shared.Select(true, true) == 1);
	CHECK(EquippedLights{}.Select(false, false) == 0);
}

TEST_CASE("Parallel grouping preserves transitive membership and prepared anchor boundaries", "[dx12][shadow]")
{
	using Groups = std::vector<std::vector<size_t>>;
	const auto grouping = BuildTestGrouping(64, 32, { { .position = { 0, 0, 0 }, .referenceID = 1 } },
		{ { .position = { 20, 0, 0 }, .runtimeIdentity = 1 },
			{ .position = { 70, 0, 0 }, .runtimeIdentity = 2 },
			{ .position = { 120, 0, 0 }, .runtimeIdentity = 3 },
			{ .position = { 170, 0, 0 }, .runtimeIdentity = 4 },
			{ .position = { 400, 0, 0 }, .runtimeIdentity = 5 } });
	CHECK(grouping.preparedRuntime == Groups{ { 0 } });
	CHECK(grouping.runtimeGroups == Groups{ { 1, 2, 3 }, { 4 } });
}

TEST_CASE("Equal merged emitters keep one emitter's intensity at their weighted centre", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Light = ConsolidationLight;
	const std::array<Light, 4> braziers{ Light{ .position = { -12, 0, 0 } }, Light{ .position = { 12, 0, 0 } },
		Light{ .position = { 0, -12, 0 } }, Light{ .position = { 0, 12, 0 } } };
	PeakEmission peak;
	WeightedCentre centre;
	for (size_t i = 0; i < braziers.size(); ++i)
		centre.Add(braziers[i].position, peak.Consider(braziers[i].color, braziers[i].fade, i));
	Light merged{ .position = { 99, 99, 99 } };
	peak.Apply(merged);
	REQUIRE(centre.Apply(merged.position));
	CHECK(peak.source == 0);
	CHECK(merged.color.x * merged.fade == 1);
	CHECK(merged.position.x == 0);
	CHECK(merged.position.y == 0);
	CHECK(merged.position.z == 0);
}

TEST_CASE("A merged centre leans toward the brighter emitter", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Position = ConsolidationLight::Vector;
	WeightedCentre centre;
	centre.Add(Position{ 0, 0, 0 }, 1.0);
	centre.Add(Position{ 4, 8, 0 }, 3.0);
	Position position{};
	REQUIRE(centre.Apply(position));
	CHECK(position.x == 3);
	CHECK(position.y == 6);
	WeightedCentre dark;
	dark.Add(Position{ 5, 5, 5 }, 0.0);
	Position kept{ 1, 2, 3 };
	CHECK_FALSE(dark.Apply(kept));
	CHECK(kept.x == 1);
}

TEST_CASE("Peak emission names the first strongest constituent", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Color = ConsolidationLight::Vector;
	PeakEmission peak;
	peak.Consider(Color{ 1, 1, 1 }, 3.0f, 4);
	peak.Consider(Color{ 10, 10, 10 }, 2.0f, 7);
	peak.Consider(Color{ 20, 20, 20 }, 1.0f, 9);
	CHECK(peak.source == 7);
	CHECK(peak.rgb[0] == 10);
	CHECK(peak.fade == 2);
}

TEST_CASE("A merged light keeps its winner's authored colour and fade apart", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Light = ConsolidationLight;
	PeakEmission peak;
	peak.Consider(Light::Vector{ 0.827f, 0.557f, 0.263f }, 1.0f, 0);
	peak.Consider(Light::Vector{ 0.62f, 0.314f, 0.106f }, 22.78f, 1);
	Light merged{ .color = { 0.827f, 0.557f, 0.263f } };
	peak.Apply(merged);
	CHECK(peak.source == 1);
	CHECK(merged.color.x == 0.62f);
	CHECK(merged.color.z == 0.106f);
	CHECK(merged.fade == 22.78f);
}

TEST_CASE("A prepared group is drawn at its winner's place and reach", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Light = ConsolidationLight;
	struct Member
	{
		Light light;
		bool flickers = false, prepared = false;
		Light::Vector restPosition{};
	};
	const Member anchor{ .light = { .position = { 0, 0, 0 }, .radius = 128, .emitterRadius = 2 }, .prepared = true, .restPosition = { 1, 2, 3 } };
	Light group = anchor.light;

	const Member live{ .light = { .position = { 40, 50, 60 }, .radius = 300, .emitterRadius = 7 } };
	PlaceAtWinner(live, group);
	CHECK(group.position.x == 40);
	CHECK(group.position.z == 60);
	CHECK(group.radius == 300);
	CHECK(group.emitterRadius == 7);

	const Member flicker{ .light = { .position = { 9, 9, 9 }, .radius = 90, .emitterRadius = 1 }, .flickers = true, .restPosition = { 10, 20, 30 } };
	PlaceAtWinner(flicker, group);
	CHECK(group.position.x == 10);
	CHECK(group.position.y == 20);
	CHECK(group.radius == 90);

	PlaceAtWinner(anchor, group);
	CHECK(group.position.x == 1);
	CHECK(group.radius == 128);
	CHECK(group.emitterRadius == 2);
}

TEST_CASE("A held peak re-reads only its emitter", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Color = ConsolidationLight::Vector;
	const std::array colors{ Color{ 2.8f, 2.4f, 1.9f }, Color{ 0.95f, 0.78f, 0.45f } };
	const std::array fades{ 1.0f, 3.3f };
	const std::array<uint64_t, 2> identities{ 0x5703b, 0x5502fd11 };
	const std::array<size_t, 2> members{ 0, 1 };
	const auto read = [&](size_t i) { return std::tuple{ identities[i], colors[i], fades[i] }; };
	PeakEmission peak;
	for (size_t i : members)
		peak.Consider(colors[i], fades[i], i);
	REQUIRE(peak.source == 1);
	CHECK(HoldPeak(peak, identities[0], members, read));
	CHECK(peak.source == 0);
	CHECK(peak.rgb[0] == double(colors[0].x));
	CHECK_FALSE(HoldPeak(peak, 7, members, read));
	CHECK(peak.source == 0);
}

TEST_CASE("Full RT restores the established game-unit defaults", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(kDefaultRuntimeUnificationRadius == 128);
	CHECK(kDefaultPreparedExclusionRadius == 128);
	CHECK(kFullShadowRadiusMax == 512);
	CHECK(kFullShadowRadiusStep == 4);
}

TEST_CASE("Native light observation interval handles frame wrap", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(kDefaultLightObservationFrames == 30);
	CHECK(AdaptiveLightObservationInterval(30, 0.0) == 30);
	CHECK(AdaptiveLightObservationInterval(30, 2.0) == 53);
	CHECK(AdaptiveLightObservationInterval(30, 4.0) == 75);
	CHECK(AdaptiveLightObservationInterval(30, 8.0) == 120);
	CHECK(AdaptiveLightObservationInterval(100, 8.0) == 120);
	CHECK(AdaptiveLightObservationInterval(0, 0.0) == 1);
	CHECK_FALSE(NativeLightObservationDue(129, 100, kDefaultLightObservationFrames));
	CHECK(NativeLightObservationDue(130, 100, kDefaultLightObservationFrames));
	CHECK_FALSE(NativeLightObservationDue(107, 100, 8));
	CHECK(NativeLightObservationDue(108, 100, 8));
	CHECK(NativeLightObservationDue(3, UINT32_MAX - 4, 8));
	CHECK_FALSE(NativeLightObservationDue(100, 100, 0));
	CHECK(NativeLightObservationDue(220, 100, UINT32_MAX));
}

TEST_CASE("Native packed records preserve the consolidated shadow ABI", "[dx12][shadow]")
{
	using namespace DX12Native;
	const ConsolidationLight light{ .referenceID = 0x12345678u, .position = { 1, 2, 3 }, .color = { 4, 4, 4 }, .radius = 200, .fade = 2, .emitterRadius = 5 };
	const auto packed = PackNativeLight(light);
	static_assert(sizeof(PackedNativeLight) == 64);
	CHECK(packed[0][0] == 1);
	CHECK(packed[0][3] == 200);
	CHECK(packed[1][0] == 8);
	CHECK(packed[1][1] == 25);
	CHECK(packed[1][2] == 5);
	CHECK(std::bit_cast<uint32_t>(packed[1][3]) == light.referenceID);
	CHECK(packed[3][0] == 1.0f);
	auto cluster = light;
	cluster.unifiedCount = 10;
	CHECK(PackNativeLight(cluster)[3][0] == 10.0f);
}

TEST_CASE("Loading destination uses the established spatial priority groups", "[dx12][runtime-task]")
{
	using namespace DX12;
	const auto order = LoadingPreparationOrder(42, 4096, -1, 8192);
	REQUIRE(order);
	CHECK(order->size() == 25);
	CHECK((order->front().key == SubcellKey{ 42, -1, 2 }));
	for (size_t i = 0; i < order->size(); ++i) {
		const auto& item = (*order)[i];
		CHECK(item.key.scope == 42);
		CHECK(item.predictive == (i >= kGridCapacity));
		CHECK(item.corner == (i >= kGridCapacity + kPredictiveSideCount));
		for (size_t j = 0; j < i; ++j)
			CHECK(item.key != (*order)[j].key);
	}
	CHECK_FALSE(LoadingPreparationOrder(0, 4096, 0, 0));
	CHECK_FALSE(LoadingPreparationOrder(42, 1024, 0, 0));
	CHECK_FALSE(LoadingPreparationOrder(42, 4096, std::numeric_limits<double>::infinity(), 0));
}

TEST_CASE("World clusters cover absolute light envelopes and remain camera independent", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	const std::array spheres{
		Envelope(Sphere{ { -4097, -1, 128 }, 300 }),
		Envelope(Sphere{ { 8193, 4096, -512 }, 1200 })
	};
	const auto grid = MakeGrid(spheres);
	REQUIRE(grid);
	CHECK(grid->Count() <= kMaxAxisCells * kMaxAxisCells * kMaxAxisCells);
	for (const auto& sphere : spheres)
		for (uint32_t axis = 0; axis < 3; ++axis) {
			CHECK(grid->origin[axis] <= sphere.center[axis] - sphere.radius);
			CHECK(grid->origin[axis] + grid->extent[axis] * grid->size[axis] > sphere.center[axis] + sphere.radius);
			CHECK(std::fmod(grid->origin[axis], grid->extent[axis]) == 0.0f);
		}
	CHECK_FALSE(MakeGrid({}));
}

TEST_CASE("World cluster reuse is conservative for every indexed emitter", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	const Sphere observed{ { -1024, 512, 64 }, 256 };
	const auto envelope = Envelope(observed);
	auto moved = observed;
	moved.center[0] += 32;
	CHECK(Contains(envelope, moved));
	moved.radius += 32;
	CHECK(Contains(envelope, moved));
	moved.center[0] += 1;
	CHECK_FALSE(Contains(envelope, moved));
	moved = observed;
	moved.radius = envelope.radius + 1;
	CHECK_FALSE(Contains(envelope, moved));
}

TEST_CASE("World cluster dispatch batches adapt to inventory throughput", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	CHECK(StepSize(32768, 1024) == 8192);
	CHECK(StepSize(32768, 16) == kMaxClustersPerStep);
	CHECK(StepSize(17, 1024) == 17);
	CHECK(StepSize(0, 1024) == 0);
}

TEST_CASE("Native workload control adapts capture admission without reducing worker capacity", "[dx12][runtime-task]")
{
	DX12::TaskScheduler scheduler(5, TestClock, kTestClockFrequency);
	scheduler.RecordEngineCapture(1000);
	CHECK(scheduler.CaptureAllowance(true, 4000) == 4);
	scheduler.SetPressure(0.95, false);
	CHECK(scheduler.CaptureAllowance(true, 4000) == 2);
	CHECK(scheduler.CaptureAllowance(false, 4000) == 1);
	CHECK(scheduler.Capacity() == 5);
}

TEST_CASE("Native light delivery uploads only changed live records against the exact predecessor", "[dx12][native-llf]")
{
	using namespace NativeLLF::DeliveryPolicy;
	const auto equal = [](int a, int b) { return a == b; };
	const std::array old{ 1, 2, 3, 4 };
	const std::array edited{ 1, 8, 3, 4 };
	const std::array grown{ 1, 2, 3, 4, 5 };
	const std::array shrunk{ 1, 2 };
	const auto same = Compare<int>(old, old, equal);
	CHECK(same.identical);
	CHECK(same.first == 4);
	CHECK(same.last == 4);
	const auto delta = Compare<int>(old, edited, equal);
	CHECK_FALSE(delta.identical);
	CHECK(delta.first == 1);
	CHECK(delta.last == 2);
	const auto append = Compare<int>(old, grown, equal);
	CHECK(append.first == 4);
	CHECK(append.last == 5);
	const auto shrink = Compare<int>(old, shrunk, equal);
	CHECK_FALSE(shrink.identical);
	CHECK(shrink.first == 2);
	CHECK(shrink.last == 2);
	const auto exact = UploadRange(12, 12, 4, delta);
	CHECK(exact.first == 1);
	CHECK(exact.last == 2);
	const auto skipped = UploadRange(11, 12, 4, delta);
	CHECK(skipped.first == 0);
	CHECK(skipped.last == 4);
	const auto cold = UploadRange(0, 0, 4, delta);
	CHECK(cold.first == 0);
	CHECK(cold.last == 4);
}

TEST_CASE("Native publication compatibility is independent of render frame number", "[dx12][native-llf]")
{
	using NativeLLF::DeliveryPolicy::Compatible;
	CHECK(Compatible(7, 7, 4, 4));
	CHECK_FALSE(Compatible(7, 8, 4, 4));
	CHECK_FALSE(Compatible(7, 7, 3, 4));
	// Returning to the same cell advances the context epoch, so an old
	// observation cannot become compatible through an ABA cell transition.
	CHECK_FALSE(Compatible(7, 9, 4, 4));
}

TEST_CASE("Scene cluster envelopes preserve unchanged indexed membership", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	const std::array observed{ Sphere{ { 0, 0, 0 }, 100 }, Sphere{ { 500, 0, 0 }, 100 } };
	std::vector<Sphere> first, updated;
	REQUIRE(UpdateEnvelopes(observed, {}, first));
	CHECK(EnvelopesCover(first, observed));
	auto moved = observed;
	moved[1].center[0] += 32;
	CHECK(EnvelopesCover(first, moved));
	moved[1].center[0] += 100;
	CHECK_FALSE(EnvelopesCover(first, moved));
	REQUIRE(UpdateEnvelopes(moved, first, updated));
	CHECK(updated[0].center == first[0].center);
	CHECK(updated[0].radius == first[0].radius);
	CHECK(updated[1].center == moved[1].center);
	CHECK(EnvelopesCover(updated, moved));
	CHECK_FALSE(EnvelopesCover(updated, std::span<const Sphere>(moved).first(1)));
	moved[0].radius = 0;
	CHECK_FALSE(UpdateEnvelopes(moved, updated, first));
	CHECK(first.empty());
}

TEST_CASE("Resident clusters localize dynamic membership changes and preserve static masks", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	const Grid grid{ { -1024, -1024, -1024 }, { 256, 256, 256 }, { 8, 8, 8 } };
	const std::array old{ Sphere{ { -500, 0, 0 }, 100 }, Sphere{ { 100, 0, 0 }, 80 } };
	REQUIRE(GridCovers(grid, old));
	auto next = old;
	CHECK(FindDirtyMembership(grid, old, 1, next, 1).cells.empty());
	next[1].center[0] += 300;
	const auto dynamic = FindDirtyMembership(grid, old, 1, next, 1);
	CHECK_FALSE(dynamic.rebuildStatic);
	CHECK_FALSE(dynamic.cells.empty());
	CHECK(dynamic.cells.size() < grid.Count());
	CHECK(std::ranges::is_sorted(dynamic.cells));
	CHECK(std::adjacent_find(dynamic.cells.begin(), dynamic.cells.end()) == dynamic.cells.end());
	next[0].center[1] += 300;
	CHECK(FindDirtyMembership(grid, old, 1, next, 1).rebuildStatic);
	CHECK(FindDirtyMembership(grid, old, 1, old, 2).rebuildStatic);
	const auto removed = FindDirtyMembership(grid, old, 1, std::span<const Sphere>(old).first(1), 1);
	CHECK_FALSE(removed.rebuildStatic);
	CHECK_FALSE(removed.cells.empty());
	next[1].center[0] = 1000;
	CHECK_FALSE(GridCovers(grid, next));
	CHECK(SameGrid(grid, grid));
}

TEST_CASE("Static bottom levels batch at aligned offsets until the video budget is spent", "[dx12][acceleration]")
{
	using namespace DX12Native;
	constexpr uint64_t kPage = 64ull * 1024ull;
	const auto committed = [](uint64_t bytes, bool) { return (bytes + kPage - 1) / kPage * kPage; };
	const std::vector<BottomRequest> requests{ { 100, 300, kPage }, { 40, 20, kPage }, { 8, 8, kPage } };
	const auto plan = [&](uint64_t a_allowance) {
		BottomBatch batch;
		for (const auto& request : requests)
			if (!batch.Add(request, 256, a_allowance, committed))
				break;
		return batch;
	};

	const auto all = plan(1ull << 30);
	REQUIRE(all.slices.size() == 3);
	CHECK_FALSE(all.overBudget);
	CHECK(all.slices[0].source == 0);
	CHECK(all.slices[1].source == 256);
	CHECK(all.slices[2].source == 512);
	CHECK(all.slices[1].scratch == 512);
	CHECK(all.slices[2].scratch == 768);
	CHECK(all.sourceBytes == 520);
	CHECK(all.scratchBytes == 776);
	CHECK(all.slices[1].result == kPage);
	CHECK(all.slices[2].result == 2 * kPage);
	CHECK(all.resultBytes == 3 * kPage);

	BottomBatch packed;
	for (const auto& request : { BottomRequest{ 100, 300, 1000 }, BottomRequest{ 40, 20, 500 }, BottomRequest{ 8, 8, 64 } })
		CHECK(packed.Add(request, 256, 3 * kPage, committed));
	REQUIRE(packed.slices.size() == 3);
	CHECK(packed.slices[1].result == 1024);
	CHECK(packed.slices[2].result == 1536);
	CHECK(packed.resultBytes == 1600);

	const auto two = plan(4 * kPage);
	CHECK(two.slices.size() == 2);
	CHECK(two.overBudget);
	CHECK(two.sourceBytes == 296);

	const auto none = plan(2 * kPage);
	CHECK(none.slices.empty());
	CHECK(none.overBudget);
}

TEST_CASE("Static bottom-level batches stop at the transient cap but always take their first build", "[dx12][acceleration]")
{
	using namespace DX12Native;
	constexpr uint64_t kMiB = 1ull << 20;
	const auto exact = [](uint64_t bytes, bool) { return bytes; };

	BottomBatch large;
	CHECK(large.Add({ kBottomBatchTransientBytes, 256, 256 }, 256, 1ull << 40, exact));
	CHECK_FALSE(large.Add({ 256, 256, 256 }, 256, 1ull << 40, exact));
	CHECK(large.slices.size() == 1);
	CHECK_FALSE(large.overBudget);

	BottomBatch filled;
	while (filled.Add({ kMiB, kMiB, kMiB }, 256, 1ull << 40, exact)) {}
	CHECK(filled.slices.size() == kBottomBatchTransientBytes / (2 * kMiB));
	CHECK(filled.sourceBytes + filled.scratchBytes == kBottomBatchTransientBytes);
	CHECK_FALSE(filled.overBudget);
}

TEST_CASE("Compacted bottom levels pack at aligned offsets only when they commit fewer pages", "[dx12][acceleration]")
{
	using namespace DX12Native;
	constexpr uint64_t kPage = 64ull * 1024ull;

	const auto packed = PlanCompaction({ 1000, 500, 64 }, 256, 3 * kPage, kPage);
	REQUIRE(packed.offsets.size() == 3);
	CHECK(packed.offsets[1] == 1024);
	CHECK(packed.offsets[2] == 1536);
	CHECK(packed.bytes == 1600);

	CHECK(PlanCompaction({ 1000 }, 256, kPage, kPage).offsets.empty());
	CHECK(PlanCompaction({ kPage, kPage }, 256, 2 * kPage, kPage).offsets.empty());
	CHECK(PlanCompaction({ kPage, 0 }, 256, 8 * kPage, kPage).offsets.empty());
	CHECK(PlanCompaction({}, 256, kPage, kPage).offsets.empty());
}

TEST_CASE("A drawn shape held at its exact pose is answered by its key", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::array<float, 13> pose{ 1.0f, 10.0f, 20.0f, 30.0f, 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	const auto key = MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20);
	CHECK(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20));

	auto moved = pose;
	moved[2] += 0.001f;
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, moved, 12, 20));
	auto negativeZero = pose;
	negativeZero[5] = -0.0f;
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, negativeZero, 12, 20));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1008, 0x2000, pose, 12, 20));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2008, pose, 12, 20));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 13, 20));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 21));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20, 1));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20, 2));
}

TEST_CASE("A held shape is answered only under the scope it was remembered in", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::array<float, 13> pose{ 1.0f, 10.0f, 20.0f, 30.0f, 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	const auto key = MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20);
	const HeldGeometryScope scope{ 5, 7, 3, -4, 4096 };

	HeldGeometryCache cache;
	CHECK_FALSE(cache.Holds(key, scope));
	cache.Remember(key, scope);
	CHECK(cache.Holds(key, scope));
	auto moved = pose;
	moved[2] += 0.001f;
	CHECK_FALSE(cache.Holds(MakeHeldGeometryKey(0x1000, 0x2000, moved, 12, 20), scope));

	auto newerEpoch = scope;
	++newerEpoch.epoch;
	CHECK_FALSE(cache.Holds(key, newerEpoch));
	CHECK_FALSE(cache.Holds(key, scope));

	cache.Remember(key, scope);
	for (auto changed : { HeldGeometryScope{ 5, 8, 3, -4, 4096 }, HeldGeometryScope{ 5, 7, 4, -4, 4096 },
			 HeldGeometryScope{ 5, 7, 3, -5, 4096 }, HeldGeometryScope{ 5, 7, 3, -4, 8192 },
			 HeldGeometryScope{ 5, 7, 3, -4, 4096, true } }) {
		CHECK_FALSE(cache.Holds(key, changed));
		cache.Remember(key, scope);
	}
	CHECK(cache.Holds(key, scope));
}

TEST_CASE("A key the held shape cache never saw is never answered as held", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::array<float, 13> pose{ 1.0f, 10.0f, 20.0f, 30.0f, 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	const HeldGeometryScope scope{ 1, 1, 0, 0, 4096 };
	HeldGeometryCache cache;
	cache.Remember(MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20), scope);
	for (uint64_t object = 0x2000; object < 0x2000 + 4096 * 16; object += 16)
		REQUIRE_FALSE(cache.Holds(MakeHeldGeometryKey(object, 0x2000, pose, 12, 20), scope));
	CHECK(cache.Holds(MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20), scope));
	cache.Remember(MakeHeldGeometryKey(0, 0x2000, pose, 12, 20), scope);
	CHECK_FALSE(cache.Holds(MakeHeldGeometryKey(0, 0x2000, pose, 12, 20), scope));
}

TEST_CASE("A full set of the held shape cache gives up one slot at a time", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::array<float, 13> pose{ 1.0f, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	const HeldGeometryScope scope{ 1, 1, 0, 0, 4096 };
	std::vector<HeldGeometryKey> sameSet;
	const auto first = MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20);
	sameSet.push_back(first);
	for (uint64_t object = 0x1010; sameSet.size() < HeldGeometryCache::kWays + 2; object += 16) {
		const auto key = MakeHeldGeometryKey(object, 0x2000, pose, 12, 20);
		if (HeldGeometryCache::SetOf(key) == HeldGeometryCache::SetOf(first))
			sameSet.push_back(key);
	}

	HeldGeometryCache cache;
	for (size_t n = 0; n < HeldGeometryCache::kWays; ++n)
		cache.Remember(sameSet[n], scope);
	for (size_t n = 0; n < HeldGeometryCache::kWays; ++n)
		CHECK(cache.Holds(sameSet[n], scope));

	cache.Remember(sameSet[HeldGeometryCache::kWays], scope);
	size_t held = 0;
	for (const auto& key : sameSet)
		held += cache.Holds(key, scope) ? 1 : 0;
	CHECK(held == HeldGeometryCache::kWays);
	CHECK(cache.Holds(sameSet[HeldGeometryCache::kWays], scope));
	CHECK_FALSE(cache.Holds(sameSet[HeldGeometryCache::kWays + 1], scope));
	cache.Remember(sameSet[HeldGeometryCache::kWays], scope);
	CHECK(cache.Holds(sameSet[HeldGeometryCache::kWays], scope));
}

TEST_CASE("Baked alpha triangles retain unwelded source indices and corner barycentrics", "[dx12][alpha-bake]")
{
	using namespace NativeGeometry;
	constexpr auto a = PackAlphaBarycentrics(0.0f, 0.0f);
	constexpr auto b = PackAlphaBarycentrics(1.0f, 0.0f);
	constexpr auto c = PackAlphaBarycentrics(0.0f, 1.0f);
	constexpr auto p = MakeAlphaProvenance({ 12, 65534, 73 }, { a, b, c });
	CHECK(sizeof(AlphaTriangleProvenance) == 20);
	CHECK((p.source01 & 65535u) == 12u);
	CHECK((p.source01 >> 16u) == 65534u);
	CHECK(p.source2 == 73u);
	CHECK(p.barycentrics[0] == 0u);
	CHECK(p.barycentrics[1] == 65535u);
	CHECK(p.barycentrics[2] == 0xffff0000u);
	CHECK(PackAlphaBarycentrics(0.5f, 0.25f) == 0x40008000u);
	CHECK(PackAlphaBarycentrics(-1.0f, 2.0f) == 0xffff0000u);
}

TEST_CASE("Alpha baking keeps uniform coverage and isolates mixed coverage", "[dx12][alpha-bake]")
{
	using namespace DX12;
	CHECK(AlphaRangeClass(0.7f, 1.0f, 0.5f, 6u) == 1);
	CHECK(AlphaRangeClass(0.0f, 0.4f, 0.5f, 6u) == -1);
	CHECK(AlphaRangeClass(0.0f, 1.0f, 0.5f, 6u) == 0);
	CHECK(AlphaRangeClass(0.5f, 0.5f, 0.5f, 6u) == 1);
	CHECK(AlphaRangeClass(0.0f, 1.0f, 0.5f, 0u) == 1);
	CHECK(AlphaRangeClass(0.0f, 1.0f, 0.5f, 7u) == -1);
	CHECK(TaskLaneLimit(TaskLane::AlphaBake, 16u) == 1u);
	CHECK(TaskLaneLimit(TaskLane::SceneDecode, 16u) == 16u);
}

TEST_CASE("Native geometry source and ray purpose masks are disjoint", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	CHECK((kStaticReceivers & kAllCasters) == 0u);
	CHECK((kPreparedReceiver & kRuntimeReceiver) == 0u);
	CHECK((kPreparedCaster & kRuntimeCaster) == 0u);
	CHECK((kDynamicReceiver & (kStaticReceivers | kAllCasters)) == 0u);
	CHECK((kDynamicCaster & kStaticCasters) == 0u);
	CHECK(((kPreparedReceiver | kPreparedCaster) & kRuntimeReceiver) == 0u);
	CHECK(((kRuntimeReceiver | kRuntimeCaster) & kPreparedCaster) == 0u);
	CHECK((kRuntimeReceiver & kStaticCasters) == 0u);
	CHECK((kRuntimeCaster & kStaticReceivers) == 0u);
}

TEST_CASE("Native shadow profiles share admission and exact proximity", "[dx12][shadow]")
{
	using namespace DX12Native;
	const auto normal = ExecutionPolicy(false), overdrive = ExecutionPolicy(true);
	CHECK(normal.reach == 1.0f);
	CHECK(overdrive.reach == 1.2f);
	CHECK(StaticShadowReach(false) == normal.reach);
	CHECK(StaticShadowReach(true) == overdrive.reach);
	CHECK(normal.Admit(true, true, false));
	CHECK(normal.Admit(true, false, true));
	CHECK_FALSE(normal.Admit(false, true, true));
	CHECK_FALSE(normal.Admit(true, false, false));
	CHECK(overdrive.Admit(false, true, false));
	CHECK(overdrive.Admit(false, false, true));
	CHECK_FALSE(overdrive.Admit(true, false, false));
	for (const auto policy : { normal, overdrive }) {
		CHECK(ProximityShadowEligible(99.0 * 99.0, 100.0, policy));
		CHECK(ProximityShadowEligible(100.0 * 100.0, 100.0, policy));
		CHECK_FALSE(ProximityShadowEligible(101.0 * 101.0, 100.0, policy));
		CHECK_FALSE(ProximityShadowEligible(0.0, 0.0, policy));
	}
	CHECK(ShadowInfluenceIntersectsTile(-50.0, 100.0, 50.0, 0.0, 0.0, 4096.0));
	CHECK_FALSE(ShadowInfluenceIntersectsTile(-51.0, 100.0, 50.0, 0.0, 0.0, 4096.0));
	CHECK(ShadowInfluenceIntersectsTile(-100.0, -100.0, 1.0, -1.0, -1.0, 4096.0));
}

TEST_CASE("Engine phase requests coalesce and stay with their owning phase", "[dx12][runtime-task]")
{
	using namespace DX12;
	EngineRequestQueue<2> queue;
	EngineRequest first{ { .owner = 1, .revision = 7, .scope = 42 }, 1, 200 };
	EngineRequest other{ { .owner = 2, .phase = EnginePhase::Render }, 2, 100 };
	REQUIRE(queue.Request(first));
	first.priority = 4;
	first.deadline = 50;
	REQUIRE(queue.Request(first));
	REQUIRE(queue.Request(other));
	CHECK_FALSE(queue.Request({ { .owner = 3 } }));
	CHECK_FALSE(queue.Take(1, EnginePhase::Render));
	auto taken = queue.Take(1, EnginePhase::Game);
	REQUIRE(taken);
	CHECK(taken->key.revision == 7);
	CHECK(taken->priority == 4);
	CHECK(taken->deadline == 50);
	CHECK_FALSE(queue.Take(1, EnginePhase::Game));
	REQUIRE(queue.Take(2, EnginePhase::Render));
	const auto stats = queue.Snapshot();
	CHECK(stats.pending == 0);
	CHECK(stats.submitted == 2);
	CHECK(stats.coalesced == 1);
	CHECK(stats.rejected == 1);
	CHECK(stats.consumed == 2);
}

TEST_CASE("Character topology reuse requires identical partition bytes", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::vector<bool> valid{ true, true, true, false };
	const std::array<uint16_t, 12> source{ 0, 1, 2, 0, 0, 2, 0, 1, 3, 0, 1, 5 };
	const auto validated = ValidateCharacterTriangles(source, valid);
	CHECK(validated == std::vector<uint16_t>{ 0, 1, 2 });
	CharacterPartitionCache cache{ std::vector<uint16_t>(source.begin(), source.end()), validated };
	CHECK(cache.Matches(source));
	auto changed = source;
	changed[0] = 2;
	CHECK_FALSE(cache.Matches(changed));
	CHECK_FALSE(cache.Matches(std::span<const uint16_t>(source).first(3)));
	CHECK(ValidateCharacterTriangles(source, std::vector<bool>{ true, true, false, false }).empty());
}

TEST_CASE("Interior capture watches only relevant lifecycle events after enumeration", "[dx12][runtime-task]")
{
	using namespace DX12;
	const std::array<uint32_t, 3> references{ 12, 14, 17 };
	CHECK(CaptureAffected({}, 14));
	CHECK_FALSE(CaptureAffected({}, 0));
	CHECK(CaptureAffected(references, 14));
	CHECK_FALSE(CaptureAffected(references, 15));
	CHECK(EngineCaptureBudget(4000.0, 0.5, false) == 4000.0);
	CHECK(EngineCaptureBudget(4000.0, 0.95, false) == 2000.0);
	CHECK(EngineCaptureBudget(2000.0, 0.5, true) == 1000.0);
}

TEST_CASE("Engine phase consumers cannot steal another operation", "[dx12][runtime-task]")
{
	using namespace DX12;
	EngineRequestQueue<4> queue;
	REQUIRE(queue.Request({ { .owner = 1, .operation = EngineOperation::RetireSceneModels }, 8 }));
	REQUIRE(queue.Request({ { .owner = 1, .operation = EngineOperation::PublishPreparedScene }, 1 }));
	REQUIRE(queue.Request({ { .owner = 2, .operation = EngineOperation::PublishPreparedScene }, 10 }));
	CHECK_FALSE(queue.Take(1, EnginePhase::Render, EngineOperation::PublishPreparedScene));
	auto publication = queue.Take(1, EnginePhase::Game, EngineOperation::PublishPreparedScene);
	REQUIRE(publication);
	CHECK(publication->key.operation == EngineOperation::PublishPreparedScene);
	CHECK_FALSE(queue.Take(1, EnginePhase::Game, EngineOperation::PublishPreparedScene));
	queue.CancelOwner(1);
	CHECK_FALSE(queue.Take(1, EnginePhase::Game));
	REQUIRE(queue.Take(2, EnginePhase::Game, EngineOperation::PublishPreparedScene));
	CHECK(queue.Snapshot().pending == 0);
	CHECK(queue.Snapshot().canceled == 1);
}

TEST_CASE("Pre-FG governor degrades light work before non-character rigid updates", "[dx12][runtime-task]")
{
	using namespace DX12;
	FrameRateController controller;
	for (unsigned i = 0; i < 2; ++i)
		controller.Sample(25.0, 60);
	CHECK(controller.requestedStage == 0);
	controller.Sample(25.0, 60);
	CHECK(controller.requestedStage == 1);
	CHECK(controller.applied > 0.0);
	CHECK(controller.applied < 1.0);
	for (unsigned i = 0; i < 100; ++i)
		controller.Sample(25.0, 60);
	CHECK(controller.stage == kMaximumWorkloadStage);
	CHECK(controller.applied == double(kMaximumWorkloadStage));
	CHECK(AppliedLightExclusionCount(1.5, 100) == 13);
	CHECK(AppliedLightExclusionCount(0, 100) == 0);
	CHECK(AppliedLightExclusionCount(1, 100) == 0);
	CHECK(AppliedLightExclusionCount(2, 100) == 25);
	CHECK(AppliedLightExclusionCount(3, 100) == 50);
	CHECK(AppliedLightExclusionCount(4, 100) == 75);
	CHECK(AppliedLightExclusionCount(5, 100) == 100);
	CHECK(AppliedLightExclusionCount(8, 100) == 100);
	CHECK(AppliedLightExclusionCount(2, 1) == 1);
	CHECK(AppliedLightExclusionCount(5, 0) == 0);
	CHECK(kCharacterUpdateInterval == 1u);
	CHECK(kMaximumCharacterPoseAge == 1);
	CHECK(MoverUpdateInterval(5, 4096.0f * 4096.0f) == 1);
	CHECK(MoverUpdateInterval(6, 4096.0f * 4096.0f) == 2);
	CHECK(MoverUpdateInterval(8, 4096.0f * 4096.0f) == 8);
	CHECK(MoverUpdateInterval(8, 100.0f) == 1);
	CHECK(LightInfluenceDistance(5000, 0, 0, 4000) == 1000);
	CHECK(LightInfluenceDistance(5000, 0, 0, 1000) == 4000);
	CHECK(LightInfluenceDistance(5000, 0, 0, 6000) == 0);
	CHECK(LightInfluenceDistance(5000, 0, 0, -1) == 0);
	for (unsigned i = 0; i < 80; ++i)
		controller.Sample(10.0, 60);
	CHECK(controller.stage == 8);
	for (unsigned i = 0; i < 400; ++i)
		controller.Sample(10.0, 60);
	CHECK(controller.stage < 8);
	CHECK(controller.stage > 0);
}

TEST_CASE("Pre-FG governor rejects repeated frame markers and preserves pressure across discontinuities", "[dx12][runtime-task]")
{
	DX12::AdaptiveWorkloadBudget budget;
	for (uint32_t frame = 0; frame < 24; ++frame) {
		budget.ObserveFrame(frame, int64_t(frame) * 25, 1000);
		budget.ObserveFrame(frame, int64_t(frame) * 25 + 10, 1000);
	}
	CHECK(budget.Snapshot().fps == 40.0);
	const auto stage = budget.Stage();
	const auto pressure = budget.AppliedPressure();
	CHECK(stage > 0);
	budget.ObserveFrame(50, 1250, 1000);
	CHECK(budget.Stage() == stage);
	CHECK(budget.AppliedPressure() == pressure);
	budget.ObserveFrame(51, 2000, 1000);
	CHECK(budget.Stage() == stage);
	budget.PauseTiming();
	CHECK(budget.AppliedPressure() == pressure);
	budget.Configure({ false, 60 });
	CHECK(budget.Stage() == 0);
	CHECK(DX12::UpdateDue(9, 0, 8, 1));
	CHECK_FALSE(DX12::UpdateDue(3, 0, 8, 2));
	CHECK(DX12::UpdateDue(8, 0, 8, 7));
}

TEST_CASE("Engine work admission shares the pre-FG hierarchy without delaying required work", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 0, 5000.0, true) == 1);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 1, 5000.0, false) == 2);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 3, 5000.0, false) == 4);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 6, 5000.0, false) == 8);
	CHECK(EngineWorkInterval(EngineWork::PreparedLight, 4, 3000.0, false) == 2);
	CHECK(EngineWorkInterval(EngineWork::PreparedLight, 7, 3000.0, false) == 4);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 5, 5000.0, true) == 8);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 8, 1000.0, true) == 1);
	CHECK(EngineWorkInterval(EngineWork::PreparedLight, 3, 3000.0, true) == 4);
	CHECK(EngineWorkInterval(EngineWork::RigidRefresh, 5, 5000.0, true) == 1);
	CHECK(EngineWorkInterval(EngineWork::RigidRefresh, 6, 5000.0, false) == 2);
	CHECK(EngineWorkInterval(EngineWork::RenderObservation, 8, 5000.0, false) == 8);
	CHECK(EngineWorkInterval(EngineWork::PredictiveCapture, 5, 0.0, false) == 8);
	CHECK(EngineWorkInterval(EngineWork::PredictiveCapture, 1, 0.0, false) == 1);
	AdaptiveWorkloadBudget budget;
	for (uint32_t frame = 0; frame < 100; ++frame)
		budget.ObserveFrame(frame, int64_t(frame) * 25, 1000);
	REQUIRE(budget.Stage() == 8);
	CHECK_FALSE(budget.AdmitEngineWork(EngineWork::LiveLight, 0, 3, 2, 5000.0, true, false));
	CHECK(budget.AdmitEngineWork(EngineWork::LiveLight, 0, 3, 2, 5000.0, true, true));
	CHECK(budget.AdmitEngineWork(EngineWork::LiveLight, 0, 10, 2, 5000.0, true, false));
	const auto counters = budget.Snapshot().engineWork[static_cast<size_t>(EngineWork::LiveLight)];
	CHECK(counters.admitted == 2);
	CHECK(counters.skipped == 1);
	const auto epoch = budget.ObservationEpoch();
	budget.InvalidateObservations();
	CHECK(budget.ObservationEpoch() != epoch);
}

TEST_CASE("Time-based workload governor ignores isolated hitches and paces recovery", "[dx12][runtime-task]")
{
	using namespace DX12;
	FrameRateController controller;
	for (unsigned i = 0; i < 120; ++i)
		controller.Sample(1000.0 / 60.0, 60);
	controller.Sample(200.0, 60);
	for (unsigned i = 0; i < 30; ++i)
		controller.Sample(1000.0 / 60.0, 60);
	CHECK(controller.requestedStage == 0);
	for (unsigned i = 0; i < 100; ++i)
		controller.Sample(25.0, 60);
	const auto pressure = controller.applied;
	controller.ResetTiming();
	CHECK(controller.applied == pressure);
	for (unsigned i = 0; i < 149; ++i)
		controller.Sample(10.0, 60);
	CHECK(controller.requestedStage == kMaximumWorkloadStage);
	controller.Sample(10.0, 60);
	CHECK(controller.requestedStage == kMaximumWorkloadStage - 1);
	CHECK(controller.applied > double(controller.requestedStage));
}

TEST_CASE("Background concurrency restores one worker at a time", "[dx12][runtime-task]")
{
	using namespace DX12;
	BackgroundConcurrency budget{ 7 };
	budget.Update(2, 100, 1000, false);
	CHECK(budget.limit == 2);
	budget.Update(7, 200, 1000, false);
	budget.Update(7, 699, 1000, false);
	CHECK(budget.limit == 2);
	budget.Update(7, 700, 1000, false);
	CHECK(budget.limit == 3);
	budget.Update(7, 1200, 1000, false);
	CHECK(budget.limit == 4);
	budget.Update(2, 1300, 1000, false);
	CHECK(budget.limit == 2);
	budget.Update(8, 1400, 1000, true);
	CHECK(budget.limit == 8);
}

TEST_CASE("Shared particle math preserves LOD and grouping boundaries", "[dx12][lighting]")
{
	using namespace ParticleLighting;
	CHECK(ParticleLod(10.0f, 20.0f, 40.0f) == 1.0f);
	CHECK(ParticleLod(30.0f, 20.0f, 40.0f) == 0.5f);
	CHECK(ParticleLod(40.0f, 20.0f, 40.0f) == 0.0f);
	CHECK(ParticleLod(100.0f, 20.0f, 20.0f) == 1.0f);
	CHECK(ParticleLod(100.0f, 20.0f, 0.0f) == 1.0f);
	CHECK_FALSE(SplitParticleGroup(2.0f, 3.0f, 5.0f, true));
	CHECK(SplitParticleGroup(2.0f, 4.0f, 5.0f, true));
	CHECK(SplitParticleGroup(0.0f, 0.0f, 5.0f, false));
	CHECK(WithinParticleDistance(100.0f, 10.0f));
	CHECK_FALSE(WithinParticleDistance(101.0f, 10.0f));
	CHECK(WithinParticleDistance(10000.0f, 0.0f));
}

TEST_CASE("Prepared ownership ignores noncanonical duplicate identities", "[dx12][geometry]")
{
	struct Shape
	{
		uint64_t identity;
		int value;
	};
	struct Tile
	{
		std::vector<std::shared_ptr<const Shape>> shapes;
		int metadata = 0;
	};
	const auto first = std::make_shared<const Shape>(Shape{ 1, 10 });
	const auto duplicate = std::make_shared<const Shape>(Shape{ 1, 20 });
	const auto anonymous = std::make_shared<const Shape>(Shape{ 0, 30 });
	const auto a = std::make_shared<Tile>(Tile{ { first } });
	const auto b = std::make_shared<Tile>(Tile{ { duplicate, anonymous } });
	const std::array tiles{ a, b };
	const auto equivalent = [](const Shape& x, const Shape& y) { return x.value == y.value; };
	CHECK(DX12::CanonicalPreparedMatch(tiles, *first, equivalent));
	CHECK_FALSE(DX12::CanonicalPreparedMatch(tiles, *duplicate, equivalent));
	CHECK(DX12::CanonicalPreparedMatch(tiles, *anonymous, equivalent));
	auto metadataOnly = tiles;
	metadataOnly[0] = std::make_shared<Tile>(*a);
	metadataOnly[0]->metadata = 1;
	CHECK(DX12::SamePreparedShapes(tiles, metadataOnly));
	metadataOnly[0]->shapes = { duplicate };
	CHECK_FALSE(DX12::SamePreparedShapes(tiles, metadataOnly));
}

TEST_CASE("The prepared index finds the covering shape and tells when it is gone", "[dx12][geometry]")
{
	struct Shape
	{
		uint64_t identity;
		int topology;
		float value;
	};
	struct Tile
	{
		std::vector<std::shared_ptr<const Shape>> shapes;
	};
	struct TopologyKey
	{
		using Hash = std::hash<int>;
		int operator()(const Shape& shape) const { return shape.topology; }
	};
	struct Equivalent
	{
		bool operator()(const Shape& a, const Shape& b) const { return DX12::EquivalentGeometryComponent(a.value, b.value); }
	};
	using Tiles = std::array<std::shared_ptr<const Tile>, 3>;
	using Index = DX12::PreparedShapeIndex<Tiles, TopologyKey, Equivalent>;
	const auto kept = std::make_shared<const Shape>(Shape{ 1, 7, 10.0f });
	const auto duplicate = std::make_shared<const Shape>(Shape{ 1, 7, 20.0f });
	const auto anonymous = std::make_shared<const Shape>(Shape{ 0, 7, 30.0f });
	const auto otherTopology = std::make_shared<const Shape>(Shape{ 2, 8, 40.0f });
	const Tiles tiles{ std::make_shared<const Tile>(Tile{ { kept, nullptr } }), nullptr,
		std::make_shared<const Tile>(Tile{ { duplicate, anonymous, otherTopology } }) };
	const Index index(tiles);

	// Same topology and values within the tolerance: the prepared shape itself comes back.
	CHECK(index.Find({ 9, 7, 10.005f }) == std::optional(kept));
	CHECK(index.Find({ 9, 7, 30.0f }) == std::optional(anonymous));
	// Another value, another topology, or a later copy of an identity already indexed covers nothing.
	CHECK(index.Find({ 9, 7, 11.0f }) == std::optional(std::shared_ptr<const Shape>{}));
	CHECK(index.Find({ 9, 8, 10.0f }) == std::optional(std::shared_ptr<const Shape>{}));
	CHECK(index.Find(*duplicate) == std::optional(std::shared_ptr<const Shape>{}));

	// The next revision: a cover still resident holds, one whose tile went does not, and neither does a null or a fresh equal copy.
	const Tiles next{ tiles[0], nullptr, nullptr };
	const Index later(next);
	CHECK(later.Holds(kept.get()));
	CHECK_FALSE(later.Holds(anonymous.get()));
	CHECK_FALSE(later.Holds(nullptr));
	const Shape copy = *kept;
	CHECK_FALSE(later.Holds(&copy));
	// No tiles: nothing is found and nothing holds.
	const Index empty(Tiles{});
	CHECK(empty.Find(*kept) == std::optional(std::shared_ptr<const Shape>{}));
	CHECK_FALSE(empty.Holds(kept.get()));
}

TEST_CASE("Geometry equivalence rejects nonfinite components", "[dx12][geometry]")
{
	using DX12::EquivalentGeometryComponent;
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const float inf = std::numeric_limits<float>::infinity();
	CHECK(EquivalentGeometryComponent(0.0f, 0.01f));
	CHECK_FALSE(EquivalentGeometryComponent(0.0f, 0.011f));
	CHECK_FALSE(EquivalentGeometryComponent(nan, 0.0f));
	CHECK_FALSE(EquivalentGeometryComponent(0.0f, nan));
	CHECK_FALSE(EquivalentGeometryComponent(inf, inf));
}

TEST_CASE("Particle publication rejects invalid emission and geometry", "[dx12][lighting]")
{
	using ParticleLighting::FinalizeParticleFade;
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const float inf = std::numeric_limits<float>::infinity();
	float fade = 1.0f;
	CHECK(FinalizeParticleFade(31.0f, 1.0f, 0.0f, 20.0f, 40.0f, 1.0f, 1.0f, 1.0f, fade));
	CHECK(fade == 0.5f);
	CHECK_FALSE(FinalizeParticleFade(1.0f, 1.0f, 0.0f, 0.0f, 0.0f, nan, 1.0f, 1.0f, fade));
	CHECK_FALSE(FinalizeParticleFade(inf, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, fade));
	fade = nan;
	CHECK_FALSE(FinalizeParticleFade(1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, fade));
}

TEST_CASE("Prepared coverage holds expire without dropping runtime geometry holds", "[dx12][geometry]")
{
	using namespace DX12Native;
	const HeldGeometryScope scope{ 1, 1, 0, 0, 4096 };
	const std::array<float, 13> pose{};
	const auto runtime = MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20);
	const auto prepared = MakeHeldGeometryKey(0x3000, 0x2000, pose, 12, 20);
	HeldGeometryCache cache;
	cache.Remember(runtime, scope);
	cache.Remember(prepared, scope, 5);
	CHECK(cache.Holds(prepared, scope, 5));
	CHECK_FALSE(cache.Holds(prepared, scope, 6));
	CHECK(cache.Holds(runtime, scope, 6));
	cache.Remember(prepared, scope, 6);
	CHECK(cache.Holds(prepared, scope, 6));
	auto changed = scope;
	++changed.epoch;
	CHECK_FALSE(cache.Holds(runtime, changed, 6));
	CHECK_FALSE(cache.Holds(prepared, changed, 6));
}

TEST_CASE("Native scheduling metadata preserves critical lane policy", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(kTaskLanePolicies[static_cast<size_t>(TaskLane::SurfaceVisibility)].deadlineUs == 500);
	CHECK(kTaskLanePolicies[static_cast<size_t>(TaskLane::CharacterPrepare)].priority == WorkerPriority::Deadline);
	CHECK_FALSE(IsBackgroundTask(TaskLane::CharacterPrepare));
	CHECK(TaskLaneLimit(TaskLane::CharacterPrepare, 8) == 1);
	CHECK(IsBackgroundTask(TaskLane::RuntimeGeometry));
	CHECK(TaskLaneLimit(TaskLane::RuntimeGeometry, 8) == 8);
}

TEST_CASE("NativeComposite ignores cell-only changes but detects camera and upscale changes", "[dx12][composite]")
{
	using namespace NativeComposite;
	const FrameContext context{ 12, 34, 1 };
	CHECK_FALSE(ContextChanged(std::nullopt, context));
	CHECK_FALSE(ContextChanged(context, context));
	CHECK_FALSE(ContextChanged(context, { 13, 34, 1 }));
	CHECK(ContextChanged(context, { 12, 35, 1 }));
	CHECK(ContextChanged(context, { 12, 34, 2 }));
}

TEST_CASE("Full Native diagnostic identity cannot be relabelled", "[dx12][composite]")
{
	using namespace NativeComposite;
	const FrameIdentity frame{ 12, 4 };
	const Extent extent{ 1920, 1080 };
	CHECK(MatchesDiagnostic(frame, 7, extent, frame, 7, extent));
	CHECK_FALSE(MatchesDiagnostic({ 11, 4 }, 7, extent, frame, 7, extent));
	CHECK_FALSE(MatchesDiagnostic({ 12, 3 }, 7, extent, frame, 7, extent));
	CHECK_FALSE(MatchesDiagnostic(frame, 6, extent, frame, 7, extent));
	CHECK_FALSE(MatchesDiagnostic(frame, 7, { 1280, 720 }, frame, 7, extent));
}

TEST_CASE("Full Native disables FPS-driven workload reductions", "[dx12][budget]")
{
	const DX12::AdaptiveBudgetSettings settings{ true, 60 };
	CHECK(DX12::BudgetForRenderer(settings, false).enabled);
	CHECK_FALSE(DX12::BudgetForRenderer(settings, true).enabled);
	CHECK(DX12::BudgetForRenderer(settings, true).targetFps == 60);
	DX12::AdaptiveWorkloadBudget budget;
	budget.Configure(DX12::BudgetForRenderer(settings, true));
	for (uint32_t frame = 1; frame <= 100; ++frame)
		budget.ObserveFrame(frame, int64_t(frame) * 50, 1000);
	CHECK(budget.Stage() == 0);
	CHECK(budget.AppliedPressure() == 0.0);
	CHECK(budget.AdmitEngineWork(DX12::EngineWork::RigidRefresh, 1, 100, 99, 5000.0, false, false));
}

TEST_CASE("Native light publication does not inherit the DX11 capacity", "[dx12][lights]")
{
	using NativeLLF::DeliveryPolicy::AdmitRecord;
	CHECK(AdmitRecord(true, 1023, 1024));
	CHECK_FALSE(AdmitRecord(true, 1024, 1024));
	CHECK(AdmitRecord(false, 1024, 1024));
	CHECK(AdmitRecord(false, 4096, 1024));
}

TEST_CASE("NativeTextures only preflights unshared ordinary world normals", "[dx12][textures]")
{
	using namespace NativeTextures;
	CHECK(NormalCandidate("textures\\architecture\\stone_n.dds", kNormalRole, true));
	CHECK_FALSE(NormalCandidate("textures\\architecture\\stone_n.dds", kNormalRole | 1u, true));
	CHECK_FALSE(NormalCandidate("textures\\architecture\\stone_n.dds", kNormalRole, false));
	CHECK_FALSE(NormalCandidate("textures\\interface\\icon_n.dds", kNormalRole, true));
	CHECK_FALSE(NormalCandidate("textures\\effects\\flame_n.dds", kNormalRole, true));
	CHECK_FALSE(NormalCandidate("textures\\communityshaders\\nativepbr\\dummy_normal.dds", kNormalRole, true));
	CHECK(NormalMetadataEligible(true, false, 1, 2048, 2048, 12));
	CHECK_FALSE(NormalMetadataEligible(true, true, 6, 2048, 2048, 12));
	CHECK_FALSE(NormalMetadataEligible(true, false, 2, 2048, 2048, 12));
	CHECK_FALSE(NormalMetadataEligible(true, false, 1, 0, 2048, 12));
}

TEST_CASE("Native material duds cover shared authored roles and protected assets", "[dx12][textures]")
{
	using namespace NativeTextures;
	CHECK(MaterialCandidate("textures\\architecture\\stone.dds", 1u, true));
	CHECK(MaterialCandidate("textures\\custommod\\stone_n.dds", kNormalRole, true));
	CHECK(MaterialCandidate("textures\\clutter\\stone_g.dds", 1u << 2, true));
	CHECK(MaterialCandidate("textures\\clutter\\shared.dds", 3u, true));
	CHECK_FALSE(MaterialCandidate("textures\\clutter\\stone.dds", 1u, false));
	CHECK_FALSE(MaterialCandidate("textures\\interface\\icon.dds", 1u, true));
	CHECK(MaterialCandidate("textures\\actors\\character\\facegendata\\facetint\\face.dds", 1u, true));
	CHECK_FALSE(DirectWorldCandidate("textures\\actors\\character\\facegendata\\facetint\\face.dds", false));
	CHECK_FALSE(MaterialCandidate(kWhiteDummyAsset, 1u, true));
	CHECK(MaterialCandidate("textures\\water\\water.dds", 1u, true));
	CHECK(MaterialCandidate("textures\\custompbr\\stone_rmaos.dds", 1u << 5, true));
	CHECK(DirectWorldCandidate("textures\\water\\water.dds", false));
	CHECK(DirectWorldCandidate("textures\\cubemaps\\ice.dds", false));
	CHECK(DirectWorldCandidate("textures\\customland\\soil.dds", true));
	CHECK_FALSE(DirectWorldCandidate("textures\\customland\\soil.dds", false));
	CHECK_FALSE(DirectWorldCandidate("textures\\terrain\\worldmap\\map.dds", true));
	CHECK_FALSE(DirectWorldCandidate("textures\\interface\\icon.dds", true));
	CHECK_FALSE(MaterialCandidate("textures\\loadscreenart\\dragon.dds", 1u, true));
	CHECK_FALSE(DirectWorldCandidate("textures\\loadscreens\\background.dds", true));
	CHECK_FALSE(MaterialCandidate("textures\\mainmenu\\logo.dds", 1u, true));
	CHECK(DirectSlot("textures\\landscape\\snow_n.dds", false) == kNormalSlot);
	CHECK(DirectSlot("textures\\custompbr\\stone.dds", true) == 3u);
	CHECK(DirectSlot("textures\\custompbr\\stone_rmaos.dds", false) == 3u);
	CHECK(DummyForSlot(kDiffuseSlot) == DummyKind::White);
	CHECK(DummyForSlot(kNormalSlot) == DummyKind::Normal);
	CHECK(DummyForSlot(2u) == DummyKind::Black);
}

TEST_CASE("Native camera projection classification preserves finite and infinite reverse-Z modes", "[dx12][camera]")
{
	struct MatrixFields
	{
		float _31 = 0, _32 = 0, _41 = 0, _42 = 0, _33 = 0, _34 = 1, _43 = 0, _44 = 1;
	};
	using DX12Native::ProjectionMode;
	MatrixFields m;
	m._33 = 9;
	CHECK(ProjectionMode(m) == 1);
	m._33 = -9;
	m._34 = 10;
	CHECK(ProjectionMode(m) == 2);
	m = {};
	m._43 = -1;
	CHECK(ProjectionMode(m) == 3);
	m._43 = 1;
	m._44 = 0;
	CHECK(ProjectionMode(m) == 4);
	m._31 = 0.1f;
	CHECK(ProjectionMode(m) == 0);
	m = {};
	m._33 = std::numeric_limits<float>::quiet_NaN();
	CHECK(ProjectionMode(m) == 0);
}

TEST_CASE("Texture substitution validates full source and staging mip footprints", "[dx12][textures]")
{
	using NativeTextures::DDSMipChainFits;
	const auto rgba = [](uint64_t width, uint64_t height) {
		return std::pair{ width * 4, width * height * 4 };
	};
	const auto bc1 = [](uint64_t width, uint64_t height) {
		const auto row = ((width + 3) / 4) * 8;
		return std::pair{ row, row * ((height + 3) / 4) };
	};
	constexpr uint64_t header = NativeTextures::kDDSMinimumHeaderBytes;
	CHECK(DDSMipChainFits(4, 4, 2, header + 80, 4096, 1536, 256, 512, rgba));
	CHECK_FALSE(DDSMipChainFits(4, 4, 2, header + 79, 4096, 1536, 256, 512, rgba));
	CHECK_FALSE(DDSMipChainFits(4, 4, 2, header + 80, 4096, 1535, 256, 512, rgba));
	CHECK(DDSMipChainFits(1, 1, 1, header + 8, 4096, 256, 256, 512, bc1));
	CHECK_FALSE(DDSMipChainFits(1, 1, 2, header + 16, 4096, 1024, 256, 512, bc1));
	CHECK_FALSE(DDSMipChainFits(4, 4, 1, header + 64, header + 63, 4096, 256, 512, rgba));
	CHECK_FALSE(DDSMipChainFits(4, 4, 1, header + 64, 4096, 4096, 0, 512, rgba));
}

TEST_CASE("Native rendering surface and visibility layouts preserve disjoint domains", "[dx12][geometry]")
{
	using namespace DX12Native;
	CHECK(sizeof(PrimaryVisibilityRecord) == 16);
	CHECK(sizeof(NativeGeometry::VertexAttributes) == 16);
	CHECK(sizeof(NativeGeometry::SurfaceRecord) == 472);
	CHECK(sizeof(NativeGeometry::DynamicPartRecord) == 508);
	CHECK(offsetof(NativeGeometry::DynamicPartRecord, bindBuffer) == 504);
	CHECK((NativeGeometry::kGeometryPosedAttributes & (NativeGeometry::kGeometryHasNormal | NativeGeometry::kGeometryHasTangent)) == 0u);
	const NativeGeometry::DynamicPartRecord opaquePart;
	CHECK(opaquePart.alphaTest == 0);
	CHECK(opaquePart.materialAlpha == 1.0f);
	CHECK(opaquePart.bindBuffer == UINT32_MAX);
	CHECK((kPrimaryMaxInstanceIndex & kPrimaryDynamicSurfaceBit) == 0);
	CHECK((kPrimaryMaxInstanceIndex | kPrimaryDynamicSurfaceBit) != kPrimaryMissSurface);
	CHECK((kPrimaryMaxInstanceIndex | kPrimaryDynamicSurfaceBit) != kPrimaryUnavailableSurface);
	const NativeGeometry::SurfaceRecord unavailable;
	CHECK(unavailable.flags == 0);
	CHECK(unavailable.materialIndex == UINT32_MAX);
}

TEST_CASE("Dynamic surface ranges remain local to the associated BLAS", "[dx12][geometry]")
{
	using NativeGeometry::ValidDynamicRange;
	CHECK(ValidDynamicRange(0, 3, 10));
	CHECK(ValidDynamicRange(3, 7, 10));
	CHECK_FALSE(ValidDynamicRange(10, 1, 10));
	CHECK_FALSE(ValidDynamicRange(0, 0, 10));
	CHECK_FALSE(ValidDynamicRange(11, 1, 10));
	CHECK_FALSE(ValidDynamicRange(UINT32_MAX - 1, 4, UINT32_MAX));
}

TEST_CASE("Full Native character pose retention remains bounded", "[dx12][geometry]")
{
	using DX12Native::CharacterPoseWithinAge;
	using DX12Native::kFullNativeCharacterPoseAge;
	CHECK(CharacterPoseWithinAge(20, 20, kFullNativeCharacterPoseAge));
	CHECK(CharacterPoseWithinAge(23, 20, kFullNativeCharacterPoseAge));
	CHECK_FALSE(CharacterPoseWithinAge(24, 20, kFullNativeCharacterPoseAge));
	CHECK_FALSE(CharacterPoseWithinAge(19, 20, kFullNativeCharacterPoseAge));
	CHECK_FALSE(CharacterPoseWithinAge(22, 20, 1));
}

TEST_CASE("LitLodDimmer lights a zeroed shadow light and keeps every fade", "[dx12]")
{
	const auto shadow = [] { return true; };
	const auto plain = [] { return false; };
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.0f, shadow) == 1.0f);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(1.0f, shadow) == 1.0f);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.25f, shadow) == 0.25f);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.0f, plain) == 0.0f);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.25f, plain) == 0.25f);

	int asked = 0;
	const auto counted = [&asked] { return ++asked > 0; };
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.25f, counted) == 0.25f);
	REQUIRE(asked == 0);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.0f, counted) == 1.0f);
	REQUIRE(asked == 1);
}

TEST_CASE("Static flicker holds emission and reach but leaves the current position and eligibility alone", "[dx12][shadow]")
{
	struct Light
	{
		struct Vec
		{
			float x, y, z;
		};
		Vec color, position;
		float fade, radius, emitterRadius;
		bool eligible;
	};
	const Light held{ { 1, 0.5f, 0.25f }, { 1, 2, 3 }, 0.8f, 100, 4, true };
	Light live{ { 0.5f, 0.25f, 0.1f }, { 5, 6, 7 }, 0.4f, 50, 2, false };
	DX12Native::FullShadowDetail::HoldFlickerEmission(live, held);
	CHECK(live.color.x == held.color.x);
	CHECK(live.color.y == held.color.y);
	CHECK(live.color.z == held.color.z);
	CHECK(live.fade == held.fade);
	CHECK(live.radius == held.radius);
	CHECK(live.emitterRadius == held.emitterRadius);
	CHECK(live.position.x == 5);
	CHECK_FALSE(live.eligible);
}

TEST_CASE("Native capture pressure limits new work and admits oversized meshes", "[dx12][geometry]")
{
	NativeGeometry::AcquisitionWindow window;
	CHECK(window.Admit(1, 64, 8, 8));
	CHECK_FALSE(window.Admit(1, 64, 8, 8));
	CHECK(window.deferred == 1);
	CHECK(window.Admit(2, 64, 8, 0));
	CHECK(window.Admit(2, 64, 8, 0));
	CHECK(window.bytes == 128);
	CHECK(window.Admit(3, 16u << 20, 8, 8));
	CHECK_FALSE(window.Admit(3, 1, 8, 8));
	CHECK(window.Admit(4, 1, 8, 8));
}

TEST_CASE("Held geometry expires on owner or material replacement", "[dx12][geometry]")
{
	DX12Native::HeldGeometryCache cache;
	DX12Native::HeldGeometryScope scope{};
	DX12Native::HeldGeometryKey key{};
	key.object = 1;
	key.owner = 2;
	key.material = 3;
	cache.Remember(key, scope);
	CHECK(cache.Holds(key, scope));
	key.owner = 4;
	CHECK_FALSE(cache.Holds(key, scope));
	key.owner = 2;
	key.material = 5;
	CHECK_FALSE(cache.Holds(key, scope));
}

TEST_CASE("Player reconciliation preserves ambiguous surfaces and remaps surviving triangles", "[dx12][geometry]")
{
	struct Part
	{
		uintptr_t objectIdentity;
		uint32_t firstPrimitive, primitiveCount, firstVertex, vertexCount;
		bool bindPose, attributes;
		struct Material { std::string diffusePath; } material;
	};
	std::vector<Part> parts{
		{ 1, 0, 1, 0, 3, true, true, { "" } },
		{ 2, 1, 1, 3, 3, true, true, { "" } },
		{ 1, 2, 1, 6, 3, true, true, { "body.dds" } },
		{ 1, 3, 1, 9, 3, true, true, { "layer.dds" } }
	};
	std::vector<uint32_t> indices{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
	auto different = indices;
	std::swap(different[0], different[1]);
	CHECK(NativeGeometry::ReconcilePlayer(parts, different).removed == 0);
	const auto result = NativeGeometry::ReconcilePlayer(parts, indices);
	CHECK(result.removed == 1);
	CHECK(result.missing == 2);
	REQUIRE(parts.size() == 3);
	CHECK(parts.front().objectIdentity == 2);
	CHECK(parts.back().firstPrimitive == 2);
	REQUIRE(indices.size() == 9);
	CHECK(indices.front() == 3);
	CHECK(indices.back() == 11);
	CHECK(NativeGeometry::ReconcilePlayer(parts, indices).removed == 0);
}

TEST_CASE("Native material bindings separate color and linear views", "[dx12][geometry]")
{
	using namespace NativeMaterials;
	CHECK(UsePbrLayout(true, false, false));
	CHECK(UsePbrLayout(false, true, true));
	CHECK_FALSE(UsePbrLayout(false, false, true));
	CHECK_FALSE(UsePbrLayout(false, true, false));
	TextureBindings table;
	NativeGeometry::MaterialSource material;
	material.diffusePath = material.normalPath = "textures\\shared.dds";
	material.kind = Kind::PBR;
	NativeGeometry::SurfaceRecord a, b;
	table.Bind(a, material);
	table.Bind(b, material);
	CHECK(a.materialIndex != a.normalIndex);
	CHECK(a.normalIndex == b.normalIndex);
	REQUIRE(table.paths.size() == 2);
	CHECK(table.linear[0] == 0);
	CHECK(table.linear[1] == 1);
	CHECK(a.heightIndex == UINT32_MAX);
}

TEST_CASE("Native rays cluster publication bounds cell membership", "[dx12][geometry]")
{
	using namespace NativeRays;
	const auto empty = BuildLightGrid({});
	REQUIRE(empty.words.size() == 16);
	CHECK(empty.words[3] == 0);
	const LightRecord light{ { -100, 0, 0, 150 }, { 1, 1, 1, 1 }, { 0, 0, 0, 0 }, { 0, 0, 0, 1 } };
	const auto grid = BuildLightGrid(std::vector<LightRecord>(kLightsPerCell + 1, light));
	CHECK(grid.lights == kLightsPerCell + 1);
	CHECK(grid.overflow > 0);
	REQUIRE(grid.words[7] == (16 + grid.lights * 16) * 4);
	for (size_t i = grid.words[7] / 4; i < grid.words.size(); i += kLightsPerCell + 1)
		CHECK(grid.words[i] <= kLightsPerCell);
	auto invalid = light;
	invalid.positionRadius[3] = 0;
	CHECK(BuildLightGrid({ invalid }).lights == 0);
}

TEST_CASE("Native radiance history admits bounded consecutive frames", "[dx12][geometry]")
{
	using namespace NativeRays;
	CHECK(AdmitRadianceHistory(1024, 512, 2048, 4096));
	CHECK_FALSE(AdmitRadianceHistory(1024, 512, 2049, 4096));
	CHECK_FALSE(AdmitRadianceHistory(UINT64_MAX, 512, 0, UINT64_MAX));
	CHECK_FALSE(AdmitRadianceHistory(1024, UINT64_MAX, 0, UINT64_MAX));
	CHECK_FALSE(AdmitRadianceHistory(kMaxRadianceHistoryBytes, 1, 0, UINT64_MAX));
	CHECK_FALSE(AdmitRadianceHistory(0, 512, 0, UINT64_MAX));
	CHECK_FALSE(AdmitRadianceHistory(1024, 0, 0, UINT64_MAX));
	CHECK_FALSE(AdmitRadianceHistory(1024, 512, 4097, 4096));
	CHECK(ConsecutiveRadianceFrame(1, 2, 2, 2, true));
	CHECK(ConsecutiveRadianceFrame(UINT32_MAX, 2, 0, 2, true));
	CHECK_FALSE(ConsecutiveRadianceFrame(1, 2, 2, 3, true));
	CHECK_FALSE(ConsecutiveRadianceFrame(1, 2, 3, 2, true));
	CHECK_FALSE(ConsecutiveRadianceFrame(1, 2, 2, 2, false));
	constexpr auto raw = DX12Native::kNativeRadianceRecordBytes;
	constexpr auto history = DX12Native::kNativeRadianceHistoryRecordBytes;
	CHECK(DX12Native::kNativeCompositionOffset == 48u);
	CHECK(DX12Native::kNativeRawGuideBytes == 52u);
	CHECK(raw == 68u);
	CHECK(history == 36u);
	CHECK(AdmitRadianceHistory(2560ull * 1440 * raw, 2560ull * 1440 * history, 0, UINT64_MAX));
	CHECK_FALSE(AdmitRadianceHistory(3840ull * 2160 * raw, 3840ull * 2160 * history, 0, UINT64_MAX));
}

TEST_CASE("Native landscape bindings keep valid weights and separate layers", "[dx12][geometry]")
{
	using namespace NativeGeometry;
	CHECK(ValidPackedLandscapeWeights({ 255u, 0u }));
	CHECK(ValidPackedLandscapeWeights({ 0x7f80u, 0x12340000u }));
	CHECK_FALSE(ValidPackedLandscapeWeights({ 0u, 0u }));
	CHECK_FALSE(ValidPackedLandscapeWeights({ UINT32_MAX, UINT32_MAX }));
	MaterialSource material;
	material.kind = NativeMaterials::Kind::Landscape;
	auto layers = std::make_shared<MaterialSource::LandscapeLayers>();
	layers->diffuse[0] = layers->normal[0] = "textures\\landscape\\shared.dds";
	material.landscape = layers;
	NativeMaterials::TextureBindings table;
	SurfaceRecord record;
	table.Bind(record, material);
	CHECK(record.landDiffuse[0] != record.landNormal[0]);
	CHECK(record.landDiffuse[1] == UINT32_MAX);
	CHECK(record.landWeightOffset == UINT32_MAX);
}

TEST_CASE("Native specialized material parameters remain publication local", "[dx12][geometry]")
{
	NativeGeometry::MaterialSource material;
	material.kind = NativeMaterials::Kind::Hair;
	material.features = NativeMaterials::kHairTint;
	material.tint = { 1.0f, 0.5f, 0.0f };
	material.roughness = 0.5f;
	material.specular = 0.25f;
	NativeGeometry::SurfaceRecord record;
	NativeMaterials::TextureBindings table;
	table.Bind(record, material);
	CHECK(record.materialTint == 0xff0080ffu);
	CHECK((record.materialGloss & 65535u) == 32768u);
	CHECK((record.materialGloss >> 16u) == 16384u);
	CHECK(record.materialFeatures == NativeMaterials::kHairTint);
}

TEST_CASE("An equipped clone only replaces a missing source with matching topology", "[dx12][geometry]")
{
	struct Part
	{
		uintptr_t objectIdentity, nameIdentity, sourceVertices;
		uint32_t actorIdentity, firstPrimitive, primitiveCount, firstVertex, vertexCount;
		bool activeEquipment, bindPose, attributes;
		std::array<float, 12> sourcePose{};
		struct Material { std::string diffusePath; } material;
	};
	std::vector<Part> parts{
		{ 1, 10, 100, 1, 0, 1, 0, 3, false, true, true, {}, { "" } },
		{ 2, 10, 101, 1, 1, 1, 3, 3, true, true, true, {}, { "base.dds" } },
		{ 3, 10, 102, 1, 2, 1, 6, 3, false, true, true, {}, { "base.dds" } },
		{ 4, 10, 103, 1, 3, 1, 9, 3, false, true, true, {}, { "" } }
	};
	std::vector<uint32_t> indices{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 10 };
	const auto result = NativeGeometry::ReconcileActorParts(parts, indices);
	CHECK(result.missingRemoved == 1);
	REQUIRE(parts.size() == 3);
	CHECK(parts.front().objectIdentity == 2);
	CHECK(parts.back().objectIdentity == 4);
}

TEST_CASE("Native complex parallax shares the linear packed-map binding", "[dx12][materials]")
{
	NativeMaterials::TextureBindings bindings;
	NativeGeometry::MaterialSource material;
	material.kind = NativeMaterials::Kind::Complex;
	material.propertiesPath = "textures\\stone_m.dds";
	material.heightPath = material.propertiesPath;
	material.features = NativeMaterials::kHeightAlpha;
	NativeGeometry::SurfaceRecord surface{};
	bindings.Bind(surface, material);
	CHECK(surface.heightIndex == surface.propertiesIndex);
	REQUIRE(bindings.paths.size() == 1);
	CHECK(bindings.linear.front() == 1);
	CHECK(surface.materialFeatures == NativeMaterials::kHeightAlpha);
}

TEST_CASE("Active equipment wins over a duplicate missing-source clone", "[dx12][geometry]")
{
	using NativeGeometry::SameActorSource;
	CHECK(SameActorSource(1, 2, 10, 10, 20, 20, false, true));
	CHECK_FALSE(SameActorSource(1, 2, 10, 11, 20, 20, false, true));
	CHECK_FALSE(SameActorSource(1, 2, 10, 10, 20, 21, false, true));
	CHECK_FALSE(SameActorSource(1, 2, 10, 10, 20, 20, true, true));
	CHECK_FALSE(SameActorSource(1, 2, 10, 10, 20, 20, false, false));
}

TEST_CASE("Parallax sources follow authored NIF and TruePBR slots", "[dx12][materials]")
{
	CHECK(NativeMaterials::kLegacyHeightSlot == 4u);
	CHECK(NativeMaterials::kLegacyEnvironmentMaskSlot == 2u);
	CHECK(NativeMaterials::kPbrHeightSlot == 3u);
	CHECK(NativeMaterials::kPbrPropertiesSlot == 5u);
}

TEST_CASE("Static native ownership requires matching source slice and live transform", "[dx12][geometry]")
{
	DX12::CasterSource source{ 1, 2, 3, 10, 12, 32, 6 };
	std::array<float, 12> pose{ 1, 0, 0, 12, 0, 1, 0, 10, 0, 0, 1, 8 };
	CHECK_FALSE(source.Valid());
	CHECK(source.ValidNativeSource());
	CHECK(DX12::SameCasterSource(source, source, pose, pose, true));
	auto moved = pose;
	moved[3] += 1.0f;
	CHECK_FALSE(DX12::SameCasterSource(source, source, pose, moved, true));
	auto different = source;
	different.firstIndex = 0;
	CHECK_FALSE(DX12::SameCasterSource(source, different, pose, pose, true));
}

TEST_CASE("Native spatial radiance cache memory is independent of render extent", "[dx12][geometry]")
{
	using namespace NativeRays;
	constexpr auto bytes = uint64_t(DX12Native::kNativeCacheEntries) * DX12Native::kNativeCacheRecordBytes;
	CHECK(bytes == 2ull * 1024 * 1024);
	CHECK((DX12Native::kNativeCacheEntries & (DX12Native::kNativeCacheEntries - 1)) == 0u);
	CHECK(AdmitRadianceCache(bytes, 0, bytes * 2));
	CHECK_FALSE(AdmitRadianceCache(bytes, 1, bytes * 2));
	CHECK_FALSE(AdmitRadianceCache(UINT64_MAX, 0, UINT64_MAX));
	CHECK_FALSE(AdmitRadianceCache(bytes, bytes + 1, bytes));
	CHECK_FALSE(AdmitRadianceCache(0, 0, bytes));
}

TEST_CASE("Native winter materials preserve authored classification", "[dx12][geometry]")
{
	using namespace NativeMaterials;
	CHECK(WinterMaterialFeatures(kSnowNifFlag, true, false) == kAuthoredSnow);
	CHECK(WinterMaterialFeatures(kSnowNifFlag, false, false) == 0u);
	CHECK(WinterMaterialFeatures(kSnowNifFlag, true, true) == 0u);
	CHECK(WinterMaterialFeatures(0u, true, false) == 0u);

	NativeGeometry::MaterialSource land;
	land.kind = Kind::Landscape;
	land.landscape = std::make_shared<NativeGeometry::MaterialSource::LandscapeLayers>();
	land.pbr.extra[0] = 33.f;
	land.translucency = 4;
	land.translucencyAlpha = 0;
	land.blendCode = 0x77;
	NativeGeometry::SurfaceRecord record;
	TextureBindings{}.Bind(record, land);
	CHECK(record.translucency == 0u);
	CHECK(record.translucencyAlpha == 255u);
	CHECK(record.pbrExtra[0] == 33.f);
}

TEST_CASE("Active actor clones win without dropping distinct armor surfaces", "[dx12][geometry]")
{
	struct Part
	{
		uintptr_t objectIdentity, nameIdentity, sourceVertices;
		uint32_t actorIdentity, firstPrimitive, primitiveCount, firstVertex, vertexCount;
		bool activeEquipment, bindPose, attributes;
		std::array<float, 12> sourcePose{};
		struct Material { std::string diffusePath; } material;
	};
	std::vector<Part> parts{
		{ 1, 10, 101, 1, 0, 1, 0, 3, false, true, true, {}, { "body.dds" } },
		{ 2, 10, 101, 1, 1, 1, 3, 3, true, true, true, {}, { "body.dds" } },
		{ 3, 10, 101, 1, 2, 1, 6, 3, true, true, true, {}, { "body.dds" } },
		{ 4, 10, 101, 2, 3, 1, 9, 3, true, true, true, {}, { "body.dds" } },
		{ 5, 10, 101, 1, 4, 1, 12, 3, true, true, true, { 1.0f }, { "body.dds" } },
		{ 6, 11, 102, 1, 5, 1, 15, 3, false, true, true, {}, { "" } }
	};
	std::vector<uint32_t> indices{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17 };
	const auto result = NativeGeometry::ReconcileActorParts(parts, indices);
	CHECK(result.removed == 2);
	CHECK(result.missing == 1);
	CHECK(result.missingRemoved == 0);
	REQUIRE(parts.size() == 4);
	CHECK(parts.front().objectIdentity == 2);
	CHECK(parts[1].actorIdentity == 2);
	CHECK(parts[2].objectIdentity == 5);
	CHECK(parts.back().firstPrimitive == 3);
	CHECK(indices == std::vector<uint32_t>{ 3, 4, 5, 9, 10, 11, 12, 13, 14, 15, 16, 17 });
}

TEST_CASE("Skin source retention survives copied material bindings", "[dx12][textures]")
{
	using namespace NativeTextures;
	CHECK(PreserveSkinSource(true, false, kDiffuseSlot));
	CHECK(PreserveSkinSource(true, false, kNormalSlot));
	CHECK(PreserveSkinSource(false, true, kDiffuseSlot));
	CHECK_FALSE(PreserveSkinSource(false, false, kDiffuseSlot));
	CHECK_FALSE(PreserveSkinSource(true, false, 4));
}


TEST_CASE("Native parallax smoothly rejects grazing and minified relief", "[dx12][materials]")
{
	using namespace NativeParallax;
	CHECK(Strength(0.0f, 0.0f) == 0.0f);
	CHECK(Strength(0.10f, 0.0f) == 0.0f);
	CHECK(Strength(0.25f, 0.0f) > 0.0f);
	CHECK(Strength(0.25f, 0.0f) < Strength(0.45f, 0.0f));
	CHECK(Strength(1.0f, 0.0f) == 0.35f);
	CHECK(Strength(1.0f, 3.0f) < Strength(1.0f, 2.0f));
	CHECK(Strength(1.0f, 5.0f) == 0.0f);
	CHECK(Flatten(1.0f, 1.0f) == 0.0f);
	CHECK(Flatten(0.15f, 0.0f) == 0.0f);
	CHECK(Flatten(0.15f, 0.5f) > Flatten(0.3f, 0.5f));
}

TEST_CASE("Native ray sample counts remain independent and bounded in the shader ABI", "[dx12][rays]")
{
	using NativeRays::SamplingPolicy;
	SamplingPolicy sampling;
	CHECK(sampling.Pack() == 0x1114u);
	sampling.counts = { -9, 0, 9, 2 };
	CHECK(sampling.Pack() == 0x2800u);
	sampling.counts = { 0, 0, 0, 0 };
	CHECK(sampling.Pack() == 0u);
	sampling.counts = { 8, 8, 8, 8 };
	CHECK(sampling.Pack() == 0x8888u);
	sampling.counts = { 0, 3, 5, 7 };
	CHECK(sampling.Pack() == 0x7530u);
	CHECK(sampling.PackLayout() == 0u);
	CHECK(sampling.RawBytes(1920, 1080) == 1920ull * 1080 * DX12Native::kNativeRadianceRecordBytes);
	sampling.checkerboard[0] = true;
	sampling.quarter[1] = true;
	sampling.checkerboard[2] = sampling.quarter[2] = true;
	CHECK(sampling.PackLayout() == 0x39u);
	// Odd extents must round up to avoid compact latched-pixel overruns.
	CHECK(sampling.RawBytes(7, 5) == 35ull * DX12Native::kNativeRawGuideBytes + (4ull * 5 + 4ull * 3 + 2ull * 3 + 35ull) * 4);
	const auto rr = sampling.RegenerationGroups(1920, 1080);
	CHECK(rr[0].signals == 0x9u);
	CHECK(rr[0].checker == 0x1u);
	CHECK(rr[0].width == 1920);
	CHECK(rr[1].signals == 0x6u);
	CHECK(rr[1].checker == 0x4u);
	CHECK(rr[1].width == 960);
	CHECK(rr[1].height == 540);
	const auto odd = sampling.RegenerationGroups(1922, 1080);
	CHECK(odd[0].signals == 0x9u);
	CHECK(odd[1].signals == 0u); // Half-width checkerboard cannot represent 961 columns.
	CHECK(sampling.RegenerationGroups(1921, 1080)[0].signals == 0u);
}

TEST_CASE("Radiance providers keep unavailable AMD separate from native cache", "[dx12][rays]")
{
	using namespace NativeRays;
	CHECK(SanitizeCacheMode(0) == RadianceCacheMode::Off);
	CHECK(SanitizeCacheMode(1) == RadianceCacheMode::NativeSpatial);
	CHECK(SanitizeCacheMode(2) == RadianceCacheMode::AmdFsr);
	CHECK(SanitizeCacheMode(999) == RadianceCacheMode::NativeSpatial);
	CHECK(EffectiveCacheMode(RadianceCacheMode::AmdFsr, false) == RadianceCacheMode::Off);
	CHECK(EffectiveCacheMode(RadianceCacheMode::AmdFsr, true) == RadianceCacheMode::AmdFsr);
	CHECK(EffectiveCacheMode(RadianceCacheMode::NativeSpatial, false) == RadianceCacheMode::NativeSpatial);
}

TEST_CASE("Native PBR packed and specialized textures use their authored color spaces", "[dx12][materials]")
{
	using namespace NativeMaterials;
	NativeGeometry::MaterialSource material;
	material.kind = Kind::PBR;
	material.features = kSubsurface | kFuzz;
	material.propertiesPath = "textures\\mesh_rmaos.dds";
	material.featurePath = "textures\\scatter.dds";
	material.feature2Path = "textures\\fuzz.dds";
	material.pbr.scales = { 0.8f, 0.04f, 1.5f, 0.06f };
	TextureBindings table;
	NativeGeometry::SurfaceRecord record;
	table.Bind(record, material);
	CHECK(table.linear[record.propertiesIndex] == 1);
	CHECK(table.linear[record.featureIndex] == 0);
	CHECK(table.linear[record.feature2Index] == 0);
	CHECK(record.pbrScales == material.pbr.scales);
}

TEST_CASE("Native terrain retains independent RMAOS and height bindings per layer", "[dx12][materials]")
{
	NativeGeometry::MaterialSource material;
	material.kind = NativeMaterials::Kind::Landscape;
	auto layers = std::make_shared<NativeGeometry::MaterialSource::LandscapeLayers>();
	layers->properties[0] = "textures\\dirt_rmaos.dds";
	layers->height[0] = "textures\\dirt_p.dds";
	layers->pbr[0].scales = { 0.5f, 0.03f, 2.0f, 0.04f };
	layers->pbr[0].glint = { 3.0f, 40.0f, 0.3f, 5.0f };
	material.landscape = layers;
	NativeMaterials::TextureBindings table;
	NativeGeometry::SurfaceRecord record;
	table.Bind(record, material);
	CHECK(record.landProperties[0] != UINT32_MAX);
	CHECK(record.landHeight[0] != UINT32_MAX);
	CHECK(record.landProperties[1] == UINT32_MAX);
	constexpr float maxPackedGlint = float(0xFFFFFFu);
	const std::array<float, 4> expected{ 0.5f, 0.03f, 2.0f, maxPackedGlint };
	CHECK(record.landPbrScales[0] == expected);
	CHECK(record.landPbrScales[1][3] == 0.0f);
	CHECK(table.linear[record.landProperties[0]] == 1);
	CHECK(table.linear[record.landHeight[0]] == 1);
}

TEST_CASE("Native skin profiles retain linear control, wet, detail and thickness maps", "[dx12][materials]")
{
	using namespace NativeMaterials;
	NativeGeometry::MaterialSource material;
	material.kind = Kind::Skin;
	material.features = kSkinProfile;
	material.propertiesPath = "textures\\skin_rfaos.dds";
	material.featurePath = "textures\\skin_wet.dds";
	material.feature2Path = "shaders\\skin\\skin_detail_n.dds";
	material.heightPath = "textures\\skin_thickness.dds";
	material.pbr.scales = { 0.7f, 0.35f, 0.0278f, 0.15f };
	TextureBindings table;
	NativeGeometry::SurfaceRecord record;
	table.Bind(record, material);
	CHECK(record.materialFeatures == kSkinProfile);
	CHECK(record.pbrScales == material.pbr.scales);
	CHECK(table.linear[record.propertiesIndex] == 1);
	CHECK(table.linear[record.featureIndex] == 1);
	CHECK(table.linear[record.feature2Index] == 1);
	CHECK(table.linear[record.heightIndex] == 1);
}

TEST_CASE("Native hair tangent shift is a linear data texture", "[dx12][materials]")
{
	NativeGeometry::MaterialSource material;
	material.kind = NativeMaterials::Kind::Hair;
	material.features = NativeMaterials::kHairProfile;
	material.featurePath = "shaders\\hair\\tangentshift.dds";
	NativeMaterials::TextureBindings table;
	NativeGeometry::SurfaceRecord record;
	table.Bind(record, material);
	CHECK(record.materialFeatures == NativeMaterials::kHairProfile);
	CHECK(table.linear[record.featureIndex] == 1);
}

TEST_CASE("AMD radiance cache training capacity covers each rotating sparse phase", "[dx12][radiance]")
{
	using namespace NativeRays;
	CHECK(AmdTrainingCapacity(0) == 0);
	CHECK(AmdTrainingCapacity(1) == 1);
	CHECK(AmdTrainingCapacity(32) == 1);
	CHECK(AmdTrainingCapacity(33) == 2);
	CHECK(AmdTrainingCapacity(1920u * 1080u) == 64800u);
	for (uint32_t count : { 1u, 31u, 32u, 33u, 1025u })
		for (uint32_t phase = 0; phase < kAmdTrainingPeriod; ++phase) {
			uint32_t selected = 0;
			for (uint32_t pixel = 0; pixel < count; ++pixel)
				selected += uint32_t((pixel + phase) % kAmdTrainingPeriod == 0);
			CHECK(selected <= AmdTrainingCapacity(count));
		}
}

#include "DX12NativeScene.h"
#include "AlphaBakeCapture.h"
#include "../Upscaling.h"
#include "../SnowCoverMath.h"
#include "../SnowCover.h"
#include "../WetnessEffects.h"
#include "../Skylighting.h"
#include "../FurShells.h"
#include "../NativeGeometry/NativeGeometry.h"
#include "../NativeGeometry/NativeGeometryCapture.h"
#include "../NativeMaterials/ProjectedMaterial.h"
#include "../../../package/Shaders/Common/NativeLightShadowSlot.hlsli"
#include "../../../package/Shaders/Common/NativePrimaryVisibilityABI.hlsli"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"
#include <utility>
#include "DX12ShapeEquivalence.h"
#include "Features/ReverseZ.h"
#include "NativeGeometryPolicy.h"
#include "ScenePrepMath.h"
#include "ScenePrepWorker.h"
#include "RE/B/BSMeshLODTriShape.h"
#include "../NativeGeometry/NativePlacement.h"
#include "RE/T/TESWorldSpace.h"

#include "../NativeLLF/NativeLLF.h"
#include "../NativeTextures/NativeTextures.h"
#include "../NativeTextures/TextureSourcePolicy.h"
#include "../NativeLLF/NativeLightRenderer.h"
#include "../NativeLLF/NativeLightingFeature.h"
#include "DX12Control.h"
#include "NativePipelineStartup.h"
#include "DX12ControlMode.h"
#include "DX12Resources.h"
#include "Globals.h"
#include "TruePBR.h"
#include "GpuPass.h"
#include "Menu/ThemeManager.h"
#include "RE/M/MainMenu.h"
#include "RE/N/NiDirectionalLight.h"
#include "RE/N/NiParticleSystem.h"
#include "RE/N/NiPSysData.h"
#if __has_include("RE/B/BSStripPSysData.h")
#	include "RE/B/BSStripPSysData.h"
#endif
#include "RE/B/BSSkyShaderProperty.h"
#include "RE/B/BSMultiBoundNode.h"
#include "RE/I/ImageSpaceManager.h"
#include "RE/T/TESObjectSTAT.h"
#include "RE/S/Sky.h"
#include "RE/S/Stars.h"
#include "RE/T/TES.h"
#include "RE/B/BSTriShape.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/C/Clouds.h"
#include "RE/M/Moon.h"
#include "RE/T/TESWaterForm.h"
#include "RE/E/ExtraCellWaterType.h"
#include "Utils/ActorUtils.h"
#include "RE/T/TESWeather.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/U/UI.h"
#include "State.h"
#include "Utils/ActiveClusteredLighting.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/FileSystem.h"
#include "Utils/StringUtils.h"
#include "Utils/PerfUtils.h"
#include "ShaderCache.h"
#include "NativeStats.h"
#include "Utils/TracyZones.h"
#include <Windows.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <numbers>
#include <ranges>
#include <tuple>
#include <string_view>
#include <unordered_map>

namespace DX12Native
{

	globals::FrameBuffer BuildWorldCameraFrameBuffer(const CameraStateEntry& entry)
	{
		const auto& view = entry.viewData;
		const auto viewInverse = view.viewMat.Invert();
		const auto projection = viewInverse * view.viewProjMat;
		const auto projectionUnjittered = viewInverse * view.viewProjMatrixUnjittered;
		auto frameBuffer = globals::game::frameBufferCached.nonVR;
		frameBuffer.CameraView = view.viewMat.Transpose();
		frameBuffer.CameraProj = projection.Transpose();
		frameBuffer.CameraViewProj = view.viewProjMat.Transpose();
		frameBuffer.CameraViewProjUnjittered = view.viewProjMatrixUnjittered.Transpose();
		frameBuffer.CameraPreviousViewProjUnjittered = view.previousViewProjMatrixUnjittered.Transpose();
		frameBuffer.CameraProjUnjittered = projectionUnjittered.Transpose();
		frameBuffer.CameraProjUnjitteredInverse = projectionUnjittered.Invert().Transpose();
		frameBuffer.CameraViewInverse = viewInverse.Transpose();
		frameBuffer.CameraViewProjInverse = view.viewProjMat.Invert().Transpose();
		frameBuffer.CameraProjInverse = projection.Invert().Transpose();
		frameBuffer.CameraPosAdjust = float4(entry.posAdjust.x, entry.posAdjust.y, entry.posAdjust.z, frameBuffer.CameraPosAdjust.w);
		frameBuffer.CameraPreviousPosAdjust = float4(entry.previousPosAdjust.x, entry.previousPosAdjust.y, entry.previousPosAdjust.z,
			frameBuffer.CameraPreviousPosAdjust.w);
		return frameBuffer;
	}
}

namespace
{
	struct WorldCameraObservation
	{
		uint32_t frame = UINT32_MAX;
		const RE::NiCamera* camera = nullptr;
		DX12Native::CameraStateEntry entry{};
		float jitterX = 0.0f, jitterY = 0.0f;
		bool jittered = false;
	};
	thread_local WorldCameraObservation worldCameraObservation, visibilityOfferCamera;
	thread_local uint32_t visibilityOfferWidth = 0, visibilityOfferHeight = 0;
	thread_local bool cameraPublicationInProgress = false;

	bool SameView(const RE::BSGraphics::ViewData& a, const RE::BSGraphics::ViewData& b)
	{
		return std::memcmp(&a.viewMat, &b.viewMat, sizeof(a.viewMat)) == 0 &&
		       std::memcmp(&a.viewProjMat, &b.viewProjMat, sizeof(a.viewProjMat)) == 0;
	}

	bool SamePublishedView(const RE::BSGraphics::ViewData& cache, const RE::BSGraphics::ViewData& published)
	{
		if (SameView(cache, published))
			return true;
		if (std::memcmp(&cache.viewMat, &published.viewMat, sizeof(cache.viewMat)) != 0)
			return false;
		for (bool rowAxis : { false, true }) {
			auto reversed = cache.viewProjMat;
			for (uint32_t i = 0; i < 4; ++i) {
				if (rowAxis)
					reversed.m[2][i] = reversed.m[3][i] - reversed.m[2][i];
				else
					reversed.m[i][2] = reversed.m[i][3] - reversed.m[i][2];
			}
			if (std::memcmp(&reversed, &published.viewProjMat, sizeof(reversed)) == 0)
				return true;
		}
		return false;
	}

	bool SamePosition(const RE::NiPoint3& a, const RE::NiPoint3& b)
	{
		return a.x == b.x && a.y == b.y && a.z == b.z;
	}

	bool IsWorldCameraContext()
	{
		return globals::state && globals::game::graphicsState && !globals::game::isVR && !globals::state->isMapMenuOpen &&
		       !(globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections));
	}

	void RecordWorldCamera(const DX12Native::CameraStateEntry& entry, bool jittered)
	{
		auto* graphics = globals::game::graphicsState;
		worldCameraObservation = { graphics->GetFrameCount(), RE::Main::WorldRootCamera(), entry,
			graphics->projectionPosScaleX, graphics->projectionPosScaleY, jittered };
	}

	bool RecordPublishedWorldCamera()
	{
		if (!IsWorldCameraContext() || !globals::game::shadowState)
			return false;
		const auto entry = DX12Native::GetWorldCameraStateEntry();
		if (!entry || !SamePublishedView(entry->viewData, Util::GetCameraData(0)) || !SamePosition(entry->posAdjust, Util::GetEyePosition(0)))
			return false;
		RecordWorldCamera(*entry, entry->useJitter);
		return true;
	}

	const WorldCameraObservation* FreshWorldCameraObservation(uint32_t frame)
	{
		if (!IsWorldCameraContext())
			return nullptr;
		auto* graphics = globals::game::graphicsState;
		const auto& observed = worldCameraObservation;
		const auto entry = DX12Native::GetWorldCameraStateEntry();
		if (observed.frame != frame || observed.camera != RE::Main::WorldRootCamera() || !entry ||
			observed.jitterX != graphics->projectionPosScaleX || observed.jitterY != graphics->projectionPosScaleY ||
			(!observed.jittered && (observed.jitterX != 0.0f || observed.jitterY != 0.0f)) ||
			!SameView(observed.entry.viewData, entry->viewData) || !SamePosition(observed.entry.posAdjust, entry->posAdjust))
			return nullptr;
		return &observed;
	}

	bool SameOfferCamera(const WorldCameraObservation& a, const WorldCameraObservation& b)
	{
		return a.frame == b.frame && a.camera == b.camera && a.jitterX == b.jitterX && a.jitterY == b.jitterY &&
		       a.jittered == b.jittered && SameView(a.entry.viewData, b.entry.viewData) && SamePosition(a.entry.posAdjust, b.entry.posAdjust);
	}
}

uint32_t DX12NativeScene::NativeLLFObservationInterval() const
{
	return DX12Native::AdaptiveLightObservationInterval(DX12Native::kDefaultLightObservationFrames, DX12::WorkloadBudget().AppliedPressure());
}

void DX12NativeScene::DrawSettings()
{
	const auto& control = globals::features::dx12Control;
	if (control.ExecutesLegacyShadows()) {
		bool overdrive = RTShadowsOverdrive();
		if (ImGui::Checkbox(T("menu.dx12.overdrive.rt_shadows", "RT Shadows Overdrive"), &overdrive))
			rtShadowsOverdrive.store(overdrive, std::memory_order_relaxed);
		bool soft = softShadows.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.dx12.scene.soft_shadows", "Soft Shadows"), &soft))
			softShadows.store(soft, std::memory_order_relaxed);
		float softness = shadowSoftness.load(std::memory_order_relaxed);
		ImGui::BeginDisabled(!soft);
		if (ImGui::SliderFloat(T("menu.dx12.scene.shadow_softness", "Softness"), &softness, 0.0f, 1.0f, "%.2f"))
			shadowSoftness.store(softness, std::memory_order_relaxed);
		ImGui::EndDisabled();
	}
}

namespace
{
	struct NativeTuningControl { const char* key; const char* label; float initial, low, high; };
	constexpr NativeTuningControl skyControls[]{
		{ "SkyExtinction", "Celestial extinction", 1.f, 0.f, 2.f },
		{ "SkyAerosols", "Aerosol density", 1.f, 0.f, 3.f },
		{ "SkyCloudRelight", "Cloud scattering", 0.6f, 0.f, 2.f },
		{ "SkyGlare", "Sun and moon glow", 1.f, 0.f, 3.f }
	};
	constexpr NativeTuningControl exposureControls[]{
		{ "ExposureCompensation", "Exposure compensation (EV)", 0.f, -4.f, 4.f },
		{ "MinimumExposure", "Minimum exposure", 0.125f, 0.03125f, 4.f },
		{ "MaximumExposure", "Maximum exposure", 8.f, 0.25f, 32.f },
		{ "DarkAdaptationSpeed", "Dark adaptation speed", 1.5f, 0.1f, 12.f },
		{ "LightAdaptationSpeed", "Light adaptation speed", 3.f, 0.1f, 12.f },
		{ "ExposureTrim", "Metering trim per tail", 0.05f, 0.f, 0.4f }
	};
	constexpr NativeTuningControl rayControls[]{
		{ "SecondaryReach", "Secondary ray reach", 8192.f, 256.f, 65536.f },
		{ "SpatialDepthTolerance", "Spatial relative depth tolerance", 0.025f, 0.005f, 0.2f },
		{ "TemporalDepthTolerance", "Temporal relative depth tolerance", 0.05f, 0.005f, 0.2f },
		{ "HistoryAge", "Maximum history frames", 8.f, 1.f, 32.f }
	};
	constexpr NativeTuningControl shadowControls[]{
		{ "ShadowRelativeThreshold", "Minimum relative shadow contribution", 0.01f, 0.f, 1.f },
		{ "ShadowCasterPreference", "Authored shadow caster priority boost", 0.5f, 0.f, 3.f },
		{ "ShadowEmitterScale", "Shadow emitter radius scale", 1.f, 0.f, 3.f }
	};
	constexpr NativeTuningControl transportControls[]{
		{ "RayOriginBias", "Ray origin bias", 0.2f, 0.005f, 2.f },
		{ "TransparencyLayers", "Transparent continuation layers", 4.f, 1.f, 16.f },
		{ "TransparencyCutoff", "Remaining light cutoff", 0.002f, 0.f, 0.1f },
		{ "TraceSunShadows", "Trace sun shadows", 1.f, 0.f, 1.f },
		{ "CacheMinRoughness", "Minimum roughness", 0.45f, 0.f, 1.f },
		{ "CacheMaxMetallic", "Maximum metallic", 0.5f, 0.f, 1.f },
		{ "CacheMaxTransmission", "Maximum transmission", 0.1f, 0.f, 1.f },
		{ "CacheHistoryWeight", "Refresh history weight", 0.5f, 0.f, 0.99f },
		{ "AmdMinRoughness", "Minimum roughness", 0.35f, 0.f, 1.f },
		{ "AmdMaxMetallic", "Maximum metallic", 0.2f, 0.f, 1.f },
		{ "AmdRadianceLimit", "Training and prediction radiance limit", 64.f, 1.f, 1024.f },
		{ "CachePhaseSampling", "Rotate 2x2 tracing phases", 1.f, 0.f, 1.f }
	};
	void DrawTransportSwitch(size_t index, std::atomic<float>& value)
	{
		bool enabled = value.load(std::memory_order_relaxed) >= 0.5f;
		if (ImGui::Checkbox(transportControls[index].label, &enabled))
			value.store(enabled ? 1.f : 0.f, std::memory_order_relaxed);
	}
	constexpr NativeTuningControl cacheControls[]{
		{ "CacheCellSize", "World cell size", 16.f, 2.f, 128.f },
		{ "CacheAge", "Maximum sample age", 7.f, 0.f, 32.f },
		{ "CacheRefreshPeriod", "Refresh period", 8.f, 1.f, 32.f },
		{ "AmdTrainingPeriod", "Training sample period", 32.f, 8.f, 128.f },
		{ "AmdWarmupFrames", "Warm-up frames", 16.f, 1.f, 120.f },
		{ "AmdHalfExtent", "Cache volume half extent", 32768.f, 4096.f, 131072.f }
	};
	void DrawTuning(const NativeTuningControl& c, std::atomic<float>& value, bool integer)
	{
		float v = value.load(std::memory_order_relaxed);
		if (integer) {
			int i = int(v);
			if (ImGui::SliderInt(c.label, &i, int(c.low), int(c.high), "%d", ImGuiSliderFlags_AlwaysClamp))
				value.store(float(i), std::memory_order_relaxed);
		} else if (ImGui::SliderFloat(c.label, &v, c.low, c.high, "%.3f", ImGuiSliderFlags_AlwaysClamp))
			value.store(v, std::memory_order_relaxed);
	}
}

void DX12NativeScene::DrawEyeAdaptationSettings()
{
	ImGui::SeparatorText("Sky and atmosphere");
	for (size_t i = 0; i < std::size(skyControls); ++i)
		DrawTuning(skyControls[i], skyTuning[i], false);
	ImGui::SeparatorText("Native eye adaptation");
	bool enabled = EyeAdaptationEnabled();
	if (ImGui::Checkbox("Enable native eye adaptation", &enabled))
		eyeAdaptation.store(enabled, std::memory_order_relaxed);
	ImGui::BeginDisabled(!enabled);
	for (size_t i = 0; i < std::size(exposureControls); ++i)
		DrawTuning(exposureControls[i], exposureTuning[i], false);
	ImGui::EndDisabled();
}

uint32_t DX12NativeScene::RequestedPipelineOptions() const
{
	uint32_t options = overlapStatic.load(std::memory_order_relaxed) ? DX12Native::StaticOverlap : 0u;
	if (nativeReconstruction.load(std::memory_order_relaxed) && experimentalRR.load(std::memory_order_relaxed))
		options |= DX12Native::RegenerationPack;
	if (NativeRays::kAmdRadianceCacheImplemented && nativeSamples[1].load(std::memory_order_relaxed) &&
		radianceCache.load(std::memory_order_relaxed) == NativeRays::RadianceCacheMode::AmdFsr)
		options |= DX12Native::AmdCacheApply;
	return options;
}

void DX12NativeScene::DrawRaySettings()
{
	using namespace NativeRays;
	bool overlap = overlapStatic.load(std::memory_order_relaxed);
	if (ImGui::Checkbox("Trace static visibility early", &overlap))
		overlapStatic.store(overlap, std::memory_order_relaxed);
	bool reconstruction = nativeReconstruction.load(std::memory_order_relaxed);
	if (ImGui::Checkbox("Native reconstruction", &reconstruction))
		nativeReconstruction.store(reconstruction, std::memory_order_relaxed);
	for (size_t i = 0; i < nativeSamples.size(); ++i) {
		int count = nativeSamples[i].load(std::memory_order_relaxed);
		if (ImGui::SliderInt(SamplingPolicy::labels[i], &count, SamplingPolicy::minimum[i], SamplingPolicy::maximum, "%d", ImGuiSliderFlags_AlwaysClamp))
			nativeSamples[i].store(count, std::memory_order_relaxed);
	}
	ImGui::TextDisabled("Zero transmission disables refraction. Alpha coverage and mesh effects remain active.");
	DrawTuning(rayControls[0], rayTuning[0], true);
	for (size_t i = 0; i < 3; ++i)
		DrawTuning(transportControls[i], transportTuning[i], i == 1);
	DrawTransportSwitch(3, transportTuning[3]);
	for (size_t i = 0; i < shadowPolicy.size(); ++i)
		DrawTuning(shadowControls[i], shadowPolicy[i], false);
	const auto gridStats = primaryVisibility.GetStatus();
	if (overlap)
		ImGui::TextDisabled("Static hits reused in %llu / %llu frames | No free buffer %llu",
			gridStats.value("staticReuses", 0ull), gridStats.value("staticOffers", 0ull), gridStats.value("staticSlotMisses", 0ull));
	ImGui::TextDisabled("Local lights %u | Saturated cells %u | Dropped memberships %u",
		gridStats.value("clusteredLights", 0u), gridStats.value("overfullCells", 0u), gridStats.value("clusterOverflow", 0u));
	ImGui::BeginDisabled(!reconstruction);
	bool rr = experimentalRR.load(std::memory_order_relaxed);
	if (ImGui::Checkbox("Test FSR Ray Regeneration", &rr))
		experimentalRR.store(rr, std::memory_order_relaxed);
	if (rr && reconstruction && !primaryVisibility.GetStatus().value("amdRayRegenerationMask", 0u))
		ImGui::TextDisabled("No RR signals active. Using native reconstruction.");
	for (size_t i = 1; i < std::size(rayControls); ++i)
		DrawTuning(rayControls[i], rayTuning[i], i == 3);
	for (size_t i = 0; i < nativeSamples.size(); ++i) {
		ImGui::PushID(int(i));
		ImGui::SeparatorText(SamplingPolicy::signalLabels[i]);
		bool checker = nativeCheckerboard[i].load(std::memory_order_relaxed);
		if (ImGui::Checkbox("Checkerboarding", &checker))
			nativeCheckerboard[i].store(checker, std::memory_order_relaxed);
		bool quarter = nativeQuarter[i].load(std::memory_order_relaxed);
		if (ImGui::Checkbox("Quarter resolution", &quarter))
			nativeQuarter[i].store(quarter, std::memory_order_relaxed);
		ImGui::PopID();
	}
	ImGui::EndDisabled();
}

void DX12NativeScene::DrawRadianceCacheSettings()
{
	using namespace NativeRays;
	int cache = int(radianceCache.load(std::memory_order_relaxed));
	const char* modes[]{ "Off", "Native spatial cache", "AMD FSR" };
	if (ImGui::Combo("Radiance cache provider", &cache, modes, int(std::size(modes))))
		radianceCache.store(SanitizeCacheMode(uint32_t(cache)), std::memory_order_relaxed);
	const auto info = primaryVisibility.GetStatus();
	if (cache != int(RadianceCacheMode::Off)) {
		if (!nativeSamples[1].load(std::memory_order_relaxed))
			ImGui::TextWrapped("Indirect rays are disabled. The cache and its overlay are inactive.");
		else if (cache == int(RadianceCacheMode::NativeSpatial) && experimentalRR.load(std::memory_order_relaxed) && nativeReconstruction.load(std::memory_order_relaxed))
			ImGui::TextWrapped("Ray Regeneration requires hit distances and bypasses spatial reuse on the signals it handles.");
		if (ImGui::Button("Reset radiance cache"))
			cacheReset.fetch_add(1, std::memory_order_relaxed);
		bool overlay = cacheOverlay.load(std::memory_order_relaxed);
		if (ImGui::Checkbox("Visualize cache activity", &overlay))
			cacheOverlay.store(overlay, std::memory_order_relaxed);
		if (overlay) {
			ImGui::TextWrapped("Dark gray shows bypassed or unsampled pixels. Particles and eye adaptation are hidden in this view.");
			if (cache == int(RadianceCacheMode::NativeSpatial))
				ImGui::TextWrapped("Green shows reuse, blue shows a trace, yellow shows a deferred miss and red shows a slot collision.");
			else
				ImGui::TextWrapped("Green shows predictions, blue shows training targets and red shows native recovery.");
		}
		bool measure = measureCache.load(std::memory_order_relaxed);
		if (ImGui::Checkbox("Sample cache counters every 30 frames", &measure))
			measureCache.store(measure, std::memory_order_relaxed);
		ImGui::TextDisabled("Cache memory budget %.2f MiB (includes AMD model reserve)",
			double(info.value("cacheAllocationBytes", uint64_t{})) / (1024.0 * 1024.0));
		if (measure && info.value("cacheSampleMode", 0u) == uint32_t(cache)) {
			if (cache == int(RadianceCacheMode::NativeSpatial))
				ImGui::Text("Reused %u | Misses %u | Refreshed %u | Collisions %u",
					info.value("cacheHits", 0u), info.value("cacheMisses", 0u),
					info.value("cacheRefreshes", 0u), info.value("cacheCollisions", 0u));
			else
				ImGui::Text("Inference requests %u | Training samples %u",
					info.value("cacheQueries", 0u), info.value("cacheTargets", 0u));
		}
	}
	if (cache == int(RadianceCacheMode::NativeSpatial)) {
		for (size_t i = 0; i < 3; ++i)
			DrawTuning(cacheControls[i], cacheTuning[i], i != 0);
		for (size_t i = 4; i < 8; ++i)
			DrawTuning(transportControls[i], transportTuning[i], false);
		DrawTransportSwitch(11, transportTuning[11]);
		const char* capacities[]{ "16 K", "32 K", "64 K", "128 K", "256 K", "512 K", "1 M" };
		int capacity = int(cacheLogSize.load(std::memory_order_relaxed)) - 14;
		if (ImGui::Combo("Spatial cache entries", &capacity, capacities, int(std::size(capacities))))
			cacheLogSize.store(uint32_t(capacity + 14), std::memory_order_relaxed);
		ImGui::TextDisabled("Resident entries %u", info.value("spatialEntries", 0u));
	} else if (cache == int(RadianceCacheMode::AmdFsr)) {
		for (size_t i = 3; i < std::size(cacheControls); ++i)
			DrawTuning(cacheControls[i], cacheTuning[i], true);
		for (size_t i = 8; i < 11; ++i)
			DrawTuning(transportControls[i], transportTuning[i], false);
		const char* strategies[]{ "Train and infer", "Training only", "Freeze trained model" };
		int strategy = int(amdCacheMode.load(std::memory_order_relaxed));
		if (ImGui::Combo("AMD model mode", &strategy, strategies, int(std::size(strategies))))
			amdCacheMode.store(uint32_t(strategy), std::memory_order_relaxed);
		ImGui::Text("AMD model epochs: %u", info.value("amdCacheFrames", 0u));
		if (strategy == 2 && !info.value("amdFrozen", false))
			ImGui::TextWrapped("Completing warm-up before freezing inference weights.");
		if (!info.value("amdCacheActive", false))
			ImGui::TextWrapped("AMD cache pending or unavailable; native ray lighting remains active.");
	}
}

namespace
{
	struct SnowControl { const char* key; const char* label; float initial, low, high; };
	constexpr SnowControl snowControls[]{
		{ "MinAngle", "Minimum slope", 0.3f, 0.0f, 0.99f },
		{ "MaxAngle", "Maximum slope", 0.9f, 0.01f, 1.0f },
		{ "PeakMainAngle", "Snow slope preference", 0.45f, 0.0f, 1.0f },
		{ "PeakAltAngle", "Alternate snow slope preference", 0.9f, 0.0f, 1.0f },
		{ "UVScale", "Texture scale", 0.5f, 0.001f, 10.0f },
		{ "MainSpec", "Snow specularity", 0.02f, 0.0f, 1.0f },
		{ "AltSpec", "Alternate snow specularity", 0.02f, 0.0f, 1.0f },
		{ "WeatherStrength", "Weather accumulation strength", 1.0f, 0.0f, 2.0f }
	};
}
void DX12NativeScene::DrawMaterialSettings()
{
	ImGui::SeparatorText("Snow cover");
	bool enabled = snowOverride.load(std::memory_order_relaxed);
	if (ImGui::Checkbox("Override world snow properties", &enabled))
		snowOverride.store(enabled, std::memory_order_relaxed);
	ImGui::BeginDisabled(!enabled);
	for (size_t i = 0; i < std::size(snowControls); ++i) {
		const auto& c = snowControls[i];
		float value = snowValues[i].load(std::memory_order_relaxed);
		if (ImGui::SliderFloat(c.label, &value, c.low, c.high, "%.3f", ImGuiSliderFlags_AlwaysClamp))
			snowValues[i].store(value, std::memory_order_relaxed);
	}
	ImGui::EndDisabled();
}

void DX12NativeScene::DrawNativeStatistics() const
{
	namespace stats = DX12Native::Stats;
	// Sample small value records only while this tab is visible. Never hold a
	// scene, frame slot, catalog or shader handle between UI updates.
	static thread_local json frame, textures;
	static thread_local DX12::TaskPoolStats pool;
	static thread_local int64_t next = 0;
	static thread_local bool pipelineReady = false;
	const auto now = Util::GetQpcTicks();
	if (!Util::QpcDeadlinePending(now, next)) {
		next = Util::QpcDeadlineAfterMs(now, Util::GetQpcFrequency(), 250);
		frame = primaryVisibility.GetStatus();
		auto* catalog = globals::features::dx12Control.GetNativeTextures();
		textures = catalog ? catalog->GetStreamingStatus() : json::object();
		const auto scheduler = DX12::PeekTaskScheduler();
		pool = scheduler ? scheduler->Snapshot() : DX12::TaskPoolStats{};
		pipelineReady = globals::shaderCache && globals::shaderCache->IsNativePipelineReady();
	}
	const auto mib = [](uint64_t bytes) { return double(bytes) / (1024.0 * 1024.0); };
	ImGui::SeparatorText(T("menu.dx12.native_stats.scene", "Full Native scene"));
	ImGui::TextUnformatted(pipelineReady ? T("menu.dx12.native_stats.ready", "Native pipeline ready") :
		T("menu.dx12.native_stats.pending", "Native pipeline unavailable or preparing"));
	const auto scope = frame.value("submittedScope", 0u);
	if (!frame.value("dispatches", 0ull) && !frame.value("clears", 0ull)) {
		ImGui::TextDisabled("%s", T("menu.dx12.native_stats.no_frame", "Awaiting first submission"));
	} else {
		ImGui::Text(T("menu.dx12.native_stats.frame", "Last submission %u  |  Scope %08X  |  %u x %u"),
			frame.value("submittedFrame", 0u), scope, frame.value("width", 0u), frame.value("height", 0u));
		if (frame.value("filterRequested", false)) {
			const auto required = frame.value("historyRequired", 0ull);
			const auto limit = frame.value("historyLimit", 0ull);
			if (frame.value("filterActive", false))
				ImGui::Text(T("menu.dx12.native_stats.filter", "Reconstruction active  |  Raw signals and history %.1f MiB"), mib(required));
			else if (required > limit)
				ImGui::Text(T("menu.dx12.native_stats.filter_limit", "Unfiltered  |  History needs %.1f MiB  |  Limit %.1f MiB"), mib(required), mib(limit));
			else
				ImGui::TextDisabled("%s", T("menu.dx12.native_stats.filter_deferred", "Unfiltered  |  History allocation unavailable"));
		}
		const auto instances = frame.value("staticInstances", 0u);
		const auto dynamic = frame.value("dynamicInstances", 0u);
		const auto movers = frame.value("rigidInstances", 0u);
		ImGui::Text(T("menu.dx12.native_stats.static", "Static instances %u  |  Triangles %llu  |  BLAS %u  |  TLAS %u"),
			instances, frame.value("staticTriangles", 0ull), frame.value("staticBlas", 0u), unsigned(instances != 0));
		ImGui::Text(T("menu.dx12.native_stats.sources", "Prepared shapes %llu  |  Observed %llu  |  Duplicates removed %llu"),
			frame.value("prepared", 0ull), frame.value("observed", 0ull), frame.value("duplicates", 0ull));
		ImGui::Text(T("menu.dx12.native_stats.dynamic", "Dynamic instances %u  |  Actor groups %u  |  Rigid movers %u"),
			dynamic, dynamic - std::min(dynamic, movers), movers);
		ImGui::Text(T("menu.dx12.native_stats.actor", "Actor triangles %llu  |  Dynamic BLAS references %u  |  TLAS %u"),
			frame.value("actorTriangles", 0ull), dynamic, unsigned(dynamic != 0));
		ImGui::Text(T("menu.dx12.native_stats.lights", "Clustered lights %u  |  Overflow %u  |  Overfull cells %u"),
			frame.value("clusteredLights", 0u), frame.value("clusterOverflow", 0u), frame.value("overfullCells", 0u));
		if (const auto inventory = NativeLLF::Get().GetLatest(); inventory && scope && inventory->scope == scope)
			ImGui::Text(T("menu.dx12.native_stats.inventory", "Latest light inventory %zu  |  Prepared %u"), inventory->sources.size(), unsigned(inventory->preparedCount));
	}
	ImGui::Text(T("menu.dx12.native_stats.total", "Dispatches %llu  |  Clears %llu  |  Static guide reuses %llu"),
		frame.value("dispatches", 0ull), frame.value("clears", 0ull), frame.value("staticReuses", 0ull));
	ImGui::Text(T("menu.dx12.native_stats.rebuilds", "Session BLAS builds %llu static  |  Discarded %llu  |  Actor refits %llu"),
		stats::built.load(), stats::discarded.load(), stats::refits.load());

	ImGui::SeparatorText(T("menu.dx12.native_stats.prep", "Scene preparation"));
	if (const auto grid = globals::features::dx12Resources().GetGrid(); grid && grid->requested.front().scope) {
		// Partial or missing prepared tiles can coexist with a populated runtime TLAS.
		const auto describe = [](const auto& tiles, const char* name) {
			unsigned ready = 0, partial = 0, empty = 0, pending = 0, deferred = 0, missing = 0;
			for (const auto& tile : tiles) {
				if (!tile) {
					++missing;
					continue;
				}
				using State = DX12::Tile::State;
				switch (tile->state) {
				case State::Ready: ++ready; break;
				case State::ReadyPartial:
				case State::EmptyPartial: ++partial; break;
				case State::Empty: ++empty; break;
				case State::Preparing:
				case State::Requested: ++pending; break;
				default: ++deferred; break;
				}
			}
			ImGui::Text(T("menu.dx12.native_stats.tiles", "%s  |  Ready %u  |  Partial %u  |  Empty %u  |  Pending %u  |  Retry or deferred %u  |  Unpublished %u"),
				name, ready, partial, empty, pending, deferred, missing);
		};
		if (grid->wholeCell) {
			ImGui::TextUnformatted(T("menu.dx12.native_stats.whole_cell", "Whole-cell preparation active. Predictive ring unused."));
		} else {
			describe(grid->resident, T("menu.dx12.native_stats.active", "Active tiles"));
			describe(grid->predictiveResident, T("menu.dx12.native_stats.predictive", "Predictive tiles"));
		}
		ImGui::Text(T("menu.dx12.native_stats.runtime", "Preparation scope %08X  |  Runtime shapes %zu  |  Runtime storage %.1f MiB"),
			grid->requested.front().scope, grid->runtimeShapes.size(), mib(grid->runtimeBytes));
	} else {
		ImGui::TextDisabled("%s", T("menu.dx12.native_stats.no_grid", "No prepared grid published for the current scene"));
	}
	if (pool.capacity) {
		size_t pending = 0;
		uint64_t rejected = 0;
		for (const auto& lane : pool.lanes) {
			pending += lane.pending;
			rejected += lane.rejected;
		}
		ImGui::Text(T("menu.dx12.native_stats.pool", "Workers %u / %u  |  Pending %zu  |  Rejected %llu"), pool.active, pool.capacity, pending, rejected);
		const auto describe = [](DX12::TaskLane lane, const char* label) {
			const auto& sample = pool.lanes[static_cast<size_t>(lane)];
			ImGui::Text(T("menu.dx12.native_stats.lane", "%s  |  Active %u  |  Pending %zu  |  Last queue %.2f ms  |  Work %.2f ms"),
				label, sample.active, sample.pending, sample.lastQueueUs / 1000.0, sample.lastExecutionUs / 1000.0);
		};
		describe(DX12::TaskLane::ScenePrepare, T("menu.dx12.native_stats.scene_lane", "Scene"));
		describe(DX12::TaskLane::CharacterPrepare, T("menu.dx12.native_stats.actor_lane", "Characters"));
		describe(DX12::TaskLane::Acceleration, T("menu.dx12.native_stats.as_lane", "Acceleration"));
		describe(DX12::TaskLane::SurfaceVisibility, T("menu.dx12.native_stats.visibility_lane", "Visibility"));
	}

	ImGui::SeparatorText(T("menu.dx12.native_stats.streaming", "Texture streaming"));
	ImGui::Text(T("menu.dx12.native_stats.resident", "Resident %llu (%.1f MiB)  |  Pending residency %llu  |  Headers pending %llu"),
		textures.value("residentTextures", 0ull), mib(textures.value("residentAllocationBytes", 0ull)),
		textures.value("pendingResidency", 0ull), textures.value("headersPending", 0ull));
	ImGui::Text(T("menu.dx12.native_stats.uploads", "Preparing %llu  |  Pending uploads %llu  |  Batches %llu  |  %.1f MiB/s"),
		textures.value("activePreparations", 0ull), textures.value("pendingUploads", 0ull),
		textures.value("pendingBatches", 0ull), textures.value("uploadBytesPerSecond", 0.0) / (1024.0 * 1024.0));
	ImGui::Text(T("menu.dx12.native_stats.upload_memory", "Staging in use %.1f MiB  |  Pooled %.1f MiB  |  Failed uploads %llu"),
		mib(textures.value("pendingStagingBytes", 0ull)), mib(textures.value("pooledStagingBytes", 0ull)), textures.value("failedUploads", 0ull));

	ImGui::SeparatorText(T("menu.dx12.native_stats.timing", "Timings in milliseconds"));
	ImGui::Text(T("menu.dx12.native_stats.engine", "Pre-FG interval %.2f  |  Engine pre-shadow %.2f  |  Opaque %.2f  |  Pre-upscale %.2f"),
		stats::frameMs.load(), stats::captureMs.load(), stats::opaqueMs.load(), stats::preUpscaleMs.load());
	ImGui::Text(T("menu.dx12.native_stats.camera", "Camera publication %.2f (included in calling stage)"), stats::publishMs.load());
	ImGui::Text(T("menu.dx12.native_stats.handoff", "Last publication wait %.2f ms  |  Timeouts %llu  |  Busy %llu  |  No free slot %llu  |  Rejected %llu"),
		frame.value("publicationWaitMs", 0.0), frame.value("consumerTimeouts", 0ull), frame.value("busySkipped", 0ull),
		frame.value("slotDeferred", 0ull), frame.value("schedulerRejected", 0ull));
	ImGui::Text(T("menu.dx12.native_stats.fences", "GPU waits queued %llu  |  Previous and current pose fence gaps %llu / %llu"),
		frame.value("queueWaitCount", 0ull), frame.value("previousFenceGap", 0ull), frame.value("currentFenceGap", 0ull));
	if (frame.value("gpuTimingValid", false)) {
		ImGui::Text(T("menu.dx12.native_stats.gpu", "Retired GPU frame %u  |  Visibility command list %.2f  |  Primary rays %.2f"),
			frame.value("timedFrame", 0u), frame.value("commandListMs", 0.0), frame.value("primaryMs", 0.0));
		ImGui::Text(T("menu.dx12.native_stats.stages", "Radiance cache %.2f  |  Reconstruction %.2f  |  Composite %.2f"),
			frame.value("cacheMs", 0.0), frame.value("reconstructionMs", 0.0), frame.value("compositeMs", 0.0));
	} else {
		ImGui::TextDisabled("%s", T("menu.dx12.native_stats.no_gpu", "No retired GPU timestamps available"));
	}
	if (const double ms = stats::staticBuildMs.load(); ms >= 0)
		ImGui::Text(T("menu.dx12.native_stats.static_gpu", "Last static acceleration batch %.2f"), ms);
	if (const double ms = stats::actorBuildMs.load(); ms >= 0)
		ImGui::Text(T("menu.dx12.native_stats.actor_gpu", "Last skinning and actor acceleration batch %.2f"), ms);
	if (const double ms = stats::moverBuildMs.load(); ms >= 0)
		ImGui::Text(T("menu.dx12.native_stats.mover_gpu", "Last dynamic TLAS batch %.2f"), ms);

	ImGui::SeparatorText(T("menu.dx12.native_stats.memory", "Memory in MiB"));
	ImGui::Text(T("menu.dx12.native_stats.process", "Private commit %.0f (sampled peak %.0f)  |  Working set %.0f (peak %.0f)"),
		mib(stats::privateBytes.load()), mib(stats::peakPrivate.load()), mib(stats::workingSet.load()), mib(stats::peakWorkingSet.load()));
	ImGui::Text(T("menu.dx12.native_stats.local", "DXGI local %.0f / %.0f  |  Sampled peak %.0f  |  Available after reserves %.0f"),
		mib(stats::localUsage.load()), mib(stats::localBudget.load()), mib(stats::peakLocal.load()), mib(stats::availableBytes.load()));
	ImGui::Text(T("menu.dx12.native_stats.allocations", "Static BLAS %.1f  |  Static TLAS %.1f  |  Frame slots and history %.1f  |  Cache %.1f"),
		mib(frame.value("staticBlasBytes", 0ull)), mib(frame.value("staticTlasBytes", 0ull)),
		mib(frame.value("frameAllocationBytes", 0ull)), mib(frame.value("cacheAllocationBytes", 0ull)));
}

void DX12NativeScene::DrawDevSettings()
{
	const auto& control = globals::features::dx12Control;
	if (control.UsesNativeLLF()) {
		ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
		ImGui::TextDisabled(T("menu.dx12.scene.character_update_stats", "Character updates: NPC every %u frame(s) | Player every %u frame(s)"),
			DX12::kCharacterUpdateInterval, DX12::kCharacterUpdateInterval);
	}
	if (control.GetExecutionPolicy().fullNative) {
		const char* views[]{ "Off", "DX12 clear color", "DXR hit / miss", "DXR surface identity", "DXR hit distance", "DXR projected depth", "DXR static / dynamic", "DXR geometric normals", "DXR interpolated normals", "DXR UV", "DXR vertex color", "DXR unlit textured", "DXR material identity", "DXR tangent handedness", "DXR world-space tangents", "DXR rendered lighting", "Material opacity", "Alpha destination identity", "Transparent layers" };
		int mode = int(primaryDiagnosticMode);
		if (ImGui::Combo("Full Native diagnostic image", &mode, views, IM_ARRAYSIZE(views))) {
			primaryDiagnosticMode = uint32_t(mode);
			primaryVisibility.Reset();
		}
		const char* descriptions[]{
			"Native material and lighting evaluation; no diagnostic override.",
			"Uniform test color: validates native image publication and composition.",
			"White = ray hit; black = miss; magenta = unavailable.",
			"Hashed colors = surface identities; black = miss; magenta = unavailable.",
			"Grayscale = logarithmic ray distance (brighter = farther); black = miss.",
			"Grayscale = projected device depth (reverse-Z: brighter = nearer); black = miss.",
			"Blue = static geometry; orange = dynamic geometry; black = miss.",
			"RGB = world-space geometric normal, mapped from [-1, 1] to [0, 1].",
			"RGB = interpolated world-space normal, mapped from [-1, 1] to [0, 1].",
			"Red = fractional U; green = fractional V; blue = zero.",
			"RGB = interpolated vertex color.",
			"RGB = authored diffuse color, without lighting.",
			"Hashed colors = authored material identities.",
			"Green = positive tangent handedness; orange = negative handedness.",
			"RGB = interpolated world-space tangent, mapped from [-1, 1] to [0, 1].",
			"Native materials, clustered lights, shadows and secondary rays.",
			"White is opaque. Darker pixels have lower authored sheet opacity. Optical refraction is separate.",
			"Hashed surface identity directly behind a blending surface. Black means no destination geometry was needed or found.",
			"Blue-green marks transparent sheets. Green increases with depth. Red marks paths exceeding the configured layer budget."
		};
		ImGui::TextWrapped("%s", descriptions[primaryDiagnosticMode < IM_ARRAYSIZE(descriptions) ? primaryDiagnosticMode : 0u]);
		if (primaryDiagnosticMode >= DX12Native::kPrimaryDiagnosticNormals)
			ImGui::TextDisabled("Black = miss; magenta = unavailable or unsupported surface data.");
		ImGui::TextDisabled("FSR and FSR FG use native depth and motion; legacy post-processing retains its engine targets.");
		ImGui::TextDisabled("Dynamic cutouts use resident source alpha; unavailable alpha remains opaque.");
	}
	bool audit = coverageAudit.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.audit_caster_coverage", "Audit exact caster coverage"), &audit))
		coverageAudit.store(audit, std::memory_order_relaxed);
	ImGui::Text(T("menu.dx12.scene.caster_coverage_counts", "Covered: %llu | Unconfirmed: %llu"), static_cast<unsigned long long>(coveredCasterChecks.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(missingCasterChecks.load(std::memory_order_relaxed)));
	{
		int unify = int(runtimeUnificationRadius.load(std::memory_order_relaxed));
		int exclude = int(preparedExclusionRadius.load(std::memory_order_relaxed));
		if (ImGui::SliderInt(T("menu.dx12.scene.runtime_unification_radius", "Runtime light unification radius (units)"), &unify, 0, int(DX12Native::kFullShadowRadiusMax), "%d", ImGuiSliderFlags_AlwaysClamp))
			runtimeUnificationRadius.store(DX12Native::SanitizeFullShadowRadius(uint32_t(unify)), std::memory_order_relaxed);
		if (ImGui::SliderInt(T("menu.dx12.scene.prepared_exclusion_radius", "Prepared light exclusion radius (units)"), &exclude, 0, int(DX12Native::kFullShadowRadiusMax), "%d", ImGuiSliderFlags_AlwaysClamp))
			preparedExclusionRadius.store(DX12Native::SanitizeFullShadowRadius(uint32_t(exclude)), std::memory_order_relaxed);
		ImGui::TextDisabled(T("menu.dx12.scene.observation_interval_stats", "Applied observation interval: %u frames"), NativeLLFObservationInterval());
		if (control.UsesNativeLLF()) {
			if (const auto frame = NativeLLF::Get().GetLatest()) {
				ImGui::Text("%s", I18n::GetSingleton()->Format("menu.dx12.scene.native_llf_counts",
														  { { "input", std::to_string(frame->inputCount) }, { "published", std::to_string(frame->sources.size()) },
															  { "prepared", std::to_string(frame->preparedCount) } },
														  "NativeLLF: {input} input | {published} published | {prepared} prepared")
									  .c_str());
				ImGui::Text("%s", I18n::GetSingleton()->Format("menu.dx12.scene.native_llf_group_counts",
														  { { "unified", std::to_string(frame->unifiedCount) }, { "excluded", std::to_string(frame->excludedCount) },
															  { "groupings", std::to_string(frame->groupingPublications) } },
														  "Unified: {unified} | Excluded: {excluded} | Grouping publications: {groupings}")
									  .c_str());
			}
		}
	}
	auto& enabled = debugRTLights;
	bool value = enabled.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.debug_native_lights", "Preview native lights"), &value))
		enabled.store(value, std::memory_order_relaxed);
	if (control.ExecutesLegacyShadows()) {
		const char* views[]{ T("menu.dx12.scene.diag_off", "Off"), T("menu.dx12.scene.diag_distance", "Primary hit distance"),
			T("menu.dx12.scene.diag_identity", "Primary geometry identity"), T("menu.dx12.scene.diag_visibility", "Selected light raw visibility") };
		int mode = int(shadowDiagnosticMode.load(std::memory_order_relaxed));
		if (ImGui::Combo(T("menu.dx12.scene.diag_view", "Shadow diagnostic overlay"), &mode, views, IM_ARRAYSIZE(views)))
			shadowDiagnosticMode.store(uint32_t(mode), std::memory_order_relaxed);
		int light = int(shadowDiagnosticLight.load(std::memory_order_relaxed));
		if (ImGui::InputInt(T("menu.dx12.scene.diag_light", "Diagnostic shadow slot"), &light))
			shadowDiagnosticLight.store(uint32_t(std::clamp(light, 0, int(DX12Native::kMaxLightVisibilitySlots - 1))), std::memory_order_relaxed);
		const char* geometry[]{ T("menu.dx12.scene.diag_all", "All geometry"), T("menu.dx12.scene.diag_prepared", "Prepared rigid only"), T("menu.dx12.scene.diag_runtime", "Runtime rigid supplements only"), T("menu.dx12.scene.diag_dynamic", "Dynamic casters only") };
		int filter = int(shadowDiagnosticGeometry.load(std::memory_order_relaxed));
		if (ImGui::Combo(T("menu.dx12.scene.diag_geometry", "Diagnostic geometry isolation"), &filter, geometry, IM_ARRAYSIZE(geometry)))
			shadowDiagnosticGeometry.store(uint32_t(filter), std::memory_order_relaxed);
		bool receiverOnly = shadowDiagnosticReceiverOnly.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.dx12.scene.diag_receiver_only", "Isolate primary receivers only"), &receiverOnly))
			shadowDiagnosticReceiverOnly.store(receiverOnly, std::memory_order_relaxed);
		if (filter != 0)
			ImGui::TextWrapped("%s", T("menu.dx12.scene.diag_isolation_warning", "Isolation changes native geometry participation. Restore All geometry after testing."));
		ImGui::Text("%s", T("menu.dx12.scene.diag_rejection_counts", "Runtime geometry rejected draw observations:"));
		const char* reasons[]{ "", T("menu.dx12.scene.reject_hidden", "Hidden"), T("menu.dx12.scene.reject_non_lighting", "Non-lighting"),
			T("menu.dx12.scene.reject_visual_effect", "Visual effect"), T("menu.dx12.scene.reject_billboard", "Billboard"),
			T("menu.dx12.scene.reject_blended", "Blended"), T("menu.dx12.scene.reject_unbaked_alpha", "Unbaked alpha"),
			T("menu.dx12.scene.reject_non_solid", "Non-solid") };
		for (size_t i = 1; i < geometryRejectionCounts.size(); ++i)
			ImGui::Text("%s: %llu", reasons[i], static_cast<unsigned long long>(geometryRejectionCounts[i].load(std::memory_order_relaxed)));
	}
}

bool DX12NativeScene::WantsLightPreview() const
{
	return globals::features::dx12Control.ExecutesLegacyShadows() && IsNativeFrameReady() && debugRTLights.load(std::memory_order_relaxed) && globals::state && globals::state->IsDeveloperMode();
}

bool DX12NativeScene::WantsShadowDiagnostic() const
{
	return globals::features::dx12Control.ExecutesLegacyShadows() && IsNativeFrameReady() && globals::state && globals::state->IsDeveloperMode() &&
	       shadowDiagnosticMode.load(std::memory_order_relaxed) != 0;
}

bool DX12NativeScene::IsOverlayVisible() const
{
	return WantsLightPreview() || WantsShadowDiagnostic();
}

void DX12NativeScene::DrawOverlay()
{
	if (!IsOverlayVisible() || globals::state->isMapMenuOpen)
		return;
	if (WantsShadowDiagnostic())
		DrawShadowDiagnostic();
	if (!WantsLightPreview())
		return;
	const auto mask = runtime->shadows->Get(globals::game::graphicsState->GetFrameCount());
	if (!mask || mask->debugLights.empty())
		return;
	const auto* viewport = ImGui::GetMainViewport();
	auto* draw = ImGui::GetForegroundDrawList();
	constexpr float markerRadius = ThemeManager::Constants::DX12_OVERLAY_LIGHT_MARKER_RADIUS;
	constexpr float labelOffset = ThemeManager::Constants::DX12_OVERLAY_LIGHT_LABEL_OFFSET;
	const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
	const ImU32 background = ImGui::GetColorU32(ImGuiCol_PopupBg);
	for (size_t i = 0; i < mask->debugLights.size(); ++i) {
		const auto& light = mask->debugLights[i];
		float2 uv;
		if (!Util::GetWorldFocusCoord(RE::NiPoint3{ light.position.x, light.position.y, light.position.z }, uv))
			continue;
		const ImVec2 point{ viewport->Pos.x + uv.x * viewport->Size.x, viewport->Pos.y + uv.y * viewport->Size.y };
		const char* source = i < mask->debugPreparedCount ? T("menu.dx12.scene.diag_marker_prepared", "P") : T("menu.dx12.scene.diag_marker_runtime", "R");
		const auto label = light.unifiedCount > 1 ?
		                       I18n::GetSingleton()->Format("menu.dx12.scene.diag_unified_label",
								   { { "count", std::to_string(light.unifiedCount) }, { "id", std::format("{:08X}", light.referenceID) }, { "index", std::to_string(i) } },
								   "DXR U x{count} {id} #{index}") :
		                       I18n::GetSingleton()->Format("menu.dx12.scene.diag_light_label",
								   { { "source", source }, { "id", std::format("{:08X}", light.referenceID) }, { "index", std::to_string(i) } },
								   "DXR {source} {id} #{index}");
		const ImVec2 text{ point.x + labelOffset, point.y - ImGui::GetTextLineHeight() * 0.5f };
		const auto size = ImGui::CalcTextSize(label.c_str());
		draw->AddCircleFilled(point, markerRadius, color);
		draw->AddRectFilled(text, ImVec2(text.x + size.x, text.y + size.y), background);
		draw->AddText(text, color, label.c_str());
	}
}

void DX12NativeScene::DrawShadowDiagnostic()
{
	const auto* viewport = ImGui::GetMainViewport();
	auto* draw = ImGui::GetForegroundDrawList();
	const ImVec2 origin = viewport->Pos;
	const auto& capture = runtime->shadows->GetDiagnostic();
	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	const uint32_t mode = shadowDiagnosticMode.load(std::memory_order_relaxed);
	const uint32_t light = shadowDiagnosticLight.load(std::memory_order_relaxed);
	const uint32_t filter = shadowDiagnosticGeometry.load(std::memory_order_relaxed);
	const uint32_t mask = (filter == 0 ? 0xffu : filter) | (shadowDiagnosticReceiverOnly.load(std::memory_order_relaxed) ? 0x100u : 0u);
	if (!capture || capture->scope != nativeSceneScope.load(std::memory_order_acquire) ||
		uint32_t(frame - capture->frame) > 8u || capture->light != light || capture->geometryMask != mask) {
		draw->AddText(ImVec2(origin.x + ThemeManager::Constants::DX12_OVERLAY_MARGIN_X, origin.y + ThemeManager::Constants::DX12_OVERLAY_HEADER_Y),
			ThemeManager::Constants::DX12_OVERLAY_WAITING_COLOR, T("menu.dx12.scene.diag_waiting", "DXR diagnostic: waiting for completed sample"));
		return;
	}
	const uint32_t columns = (capture->width + capture->stride - 1) / capture->stride;
	const uint32_t rows = (capture->height + capture->stride - 1) / capture->stride;
	const float sx = viewport->Size.x / float(capture->width), sy = viewport->Size.y / float(capture->height);
	const auto source = [&](const DX12Native::ShadowDiagnosticPixel& pixel) {
		return (pixel[3] & 0x80000000u) ? T("menu.dx12.scene.diag_instance_dynamic", "dynamic") :
		                                  (pixel[1] < capture->preparedInstances ? T("menu.dx12.scene.diag_instance_prepared", "prepared") :
																				   T("menu.dx12.scene.diag_instance_runtime", "runtime"));
	};
	for (uint32_t y = 0; y < rows; ++y) {
		for (uint32_t x = 0; x < columns; ++x) {
			const auto& pixel = capture->samples[size_t(y) * columns + x];
			const uint32_t state = pixel[3] & 0x7fffffffu;
			ImU32 color = IM_COL32(255, 0, 255, 220);
			if (state != 0) {
				if (mode == 1) {
					const int value = int(255.0f * std::clamp(std::log2(1.0f + std::bit_cast<float>(pixel[0])) / 12.0f, 0.0f, 1.0f));
					color = IM_COL32(value, value, value, 220);
				} else if (mode == 2) {
					const uint32_t hash = (pixel[1] * 0x9e3779b9u) ^ (pixel[2] * 0x85ebca6bu) ^ ((pixel[3] & 0x80000000u) ? 0x34a681d5u : 0u);
					color = IM_COL32(48 + (hash & 0xaf), 48 + ((hash >> 8) & 0xaf), 48 + ((hash >> 16) & 0xaf), 220);
				} else {
					color = state == 3 ? IM_COL32(0, 0, 0, 230) : state == 2 ? IM_COL32(255, 255, 255, 220) :
					                                                           IM_COL32(255, 175, 0, 220);
				}
			}
			const uint32_t px = x * capture->stride, py = y * capture->stride;
			draw->AddRectFilled(ImVec2(origin.x + px * sx, origin.y + py * sy),
				ImVec2(origin.x + std::min(px + capture->stride, capture->width) * sx,
					origin.y + std::min(py + capture->stride, capture->height) * sy),
				color);
		}
	}
	const auto header = I18n::GetSingleton()->Format("menu.dx12.scene.diag_header",
		{ { "frame", std::to_string(capture->frame) },
			{ "age", std::to_string(uint32_t(frame - capture->frame)) },
			{ "stride", std::to_string(capture->stride) },
			{ "light", std::to_string(capture->light) },
			{ "lightId", std::format("{:08X}", capture->lightReference) },
			{ "legend", mode == 3 ? T("menu.dx12.scene.diag_legend_visibility", "black occluded / white visible / amber not traced / magenta no receiver") :
									T("menu.dx12.scene.diag_legend_magenta", "magenta no receiver") } },
		"DXR diagnostic | frame {frame} ({age} old) | sample every {stride} px | slot {light} / {lightId} | {legend}");
	const auto text = [&](float y, const std::string& line) {
		const ImVec2 p(origin.x + ThemeManager::Constants::DX12_OVERLAY_MARGIN_X, origin.y + y);
		const auto size = ImGui::CalcTextSize(line.c_str());
		draw->AddRectFilled(p,
			ImVec2(p.x + size.x + ThemeManager::Constants::DX12_OVERLAY_TEXT_PADDING_X, p.y + size.y + ThemeManager::Constants::DX12_OVERLAY_TEXT_PADDING_Y),
			ThemeManager::Constants::DX12_OVERLAY_TEXT_BACKGROUND);
		draw->AddText(p, ThemeManager::Constants::DX12_OVERLAY_TEXT_COLOR, line.c_str());
	};
	text(ThemeManager::Constants::DX12_OVERLAY_HEADER_Y, header);
	const auto mouse = ImGui::GetMousePos();
	if (mouse.x >= origin.x && mouse.y >= origin.y && mouse.x < origin.x + viewport->Size.x && mouse.y < origin.y + viewport->Size.y && sx > 0 && sy > 0) {
		const uint32_t x = std::min(columns - 1, uint32_t((mouse.x - origin.x) / sx) / capture->stride);
		const uint32_t y = std::min(rows - 1, uint32_t((mouse.y - origin.y) / sy) / capture->stride);
		const auto& pixel = capture->samples[size_t(y) * columns + x];
		const uint32_t state = pixel[3] & 0x7fffffffu;
		if (state == 0) {
			text(ThemeManager::Constants::DX12_OVERLAY_SAMPLE_Y, T("menu.dx12.scene.diag_sample_no_receiver", "Sample: no primary receiver"));
		} else {
			auto detail = I18n::GetSingleton()->Format("menu.dx12.scene.diag_sample",
				{ { "x", std::to_string(x * capture->stride) },
					{ "y", std::to_string(y * capture->stride) },
					{ "hit", std::format("{:.2f}", std::bit_cast<float>(pixel[0])) },
					{ "source", source(pixel) },
					{ "instance", std::to_string(pixel[1]) },
					{ "geometry", std::to_string(pixel[2]) },
					{ "state", state == 3 ? T("menu.dx12.scene.diag_state_occluded", "occluded") :
							   state == 2 ? T("menu.dx12.scene.diag_state_visible", "visible") :
											T("menu.dx12.scene.diag_state_not_traced", "not traced") } },
				"Sample ({x}, {y}) | hit {hit} | {source} instance {instance} geometry {geometry} | {state}");
			const auto scene = runtime->acceleration.GetScene();
			if (!(pixel[3] & 0x80000000u) && scene && scene->scope == capture->scope && scene->geometryRevision == capture->geometryRevision &&
				scene->inputs && pixel[1] < scene->inputs->geometry.size()) {
				const auto& shape = scene->inputs->geometry[pixel[1]];
				detail += I18n::GetSingleton()->Format("menu.dx12.scene.diag_shape_detail",
					{ { "identity", std::format("{:016X}", shape->identity) }, { "alphaBaked", std::format("{}", shape->alphaBaked) },
						{ "primaryReceiver", std::format("{}", shape->primaryReceiver) }, { "shadowCaster", std::format("{}", shape->shadowCaster) } },
					" | shape {identity} | alpha baked {alphaBaked} | receiver {primaryReceiver} caster {shadowCaster}");
			}
			text(ThemeManager::Constants::DX12_OVERLAY_SAMPLE_Y, detail);
		}
	}
}

void DX12NativeScene::LoadSettings(json& input, bool legacyShadows)
{
	const auto& profile = input;
	rtShadowsOverdrive.store(profile.value("RTShadowsOverdrive", SettingsDefaults::overdrive), std::memory_order_relaxed);
	staticLightGuides.store(profile.value("StaticLightGuides", SettingsDefaults::staticLightGuides), std::memory_order_relaxed);
	nativeReconstruction.store(profile.value("NativeReconstruction", true), std::memory_order_relaxed);
	overlapStatic.store(profile.value("OverlapStaticVisibility", true), std::memory_order_relaxed);
	for (size_t i = 0; i < shadowPolicy.size(); ++i) {
		const auto& c = shadowControls[i];
		const float v = profile.value(c.key, c.initial);
		shadowPolicy[i].store(std::isfinite(v) ? std::clamp(v, c.low, c.high) : c.initial, std::memory_order_relaxed);
	}
	experimentalRR.store(profile.value("ExperimentalRayRegeneration", false), std::memory_order_relaxed);
	for (size_t i = 0; i < std::size(transportControls); ++i) {
		const auto& c = transportControls[i];
		const float v = profile.value(c.key, c.initial);
		transportTuning[i].store(std::isfinite(v) ? std::clamp(v, c.low, c.high) : c.initial, std::memory_order_relaxed);
	}
	for (size_t i = 0; i < std::size(skyControls); ++i) {
		const auto& c = skyControls[i];
		const float v = profile.value(c.key, c.initial);
		skyTuning[i].store(std::isfinite(v) ? std::clamp(v, c.low, c.high) : c.initial, std::memory_order_relaxed);
	}
	eyeAdaptation.store(profile.value("NativeEyeAdaptation", false), std::memory_order_relaxed);
	for (size_t i = 0; i < std::size(exposureControls); ++i) {
		const auto& c = exposureControls[i];
		const float v = profile.value(c.key, c.initial);
		exposureTuning[i].store(std::isfinite(v) ? std::clamp(v, c.low, c.high) : c.initial, std::memory_order_relaxed);
	}
	for (size_t i = 0; i < std::size(rayControls); ++i) {
		const auto& c = rayControls[i];
		const float v = profile.value(c.key, c.initial);
		rayTuning[i].store(std::isfinite(v) ? std::clamp(v, c.low, c.high) : c.initial, std::memory_order_relaxed);
	}
	for (size_t i = 0; i < std::size(cacheControls); ++i) {
		const auto& c = cacheControls[i];
		const float v = profile.value(c.key, c.initial);
		cacheTuning[i].store(std::isfinite(v) ? std::clamp(v, c.low, c.high) : c.initial, std::memory_order_relaxed);
	}
	cacheLogSize.store(uint32_t(std::clamp(profile.value("CacheLogSize", 16), 14, 20)), std::memory_order_relaxed);
	amdCacheMode.store(uint32_t(std::clamp(profile.value("AmdCacheMode", 0), 0, 2)), std::memory_order_relaxed);
	const auto legacyCache = profile.value("RadianceCache", true) ? NativeRays::RadianceCacheMode::NativeSpatial : NativeRays::RadianceCacheMode::Off;
	radianceCache.store(NativeRays::SanitizeCacheMode(profile.value("RadianceCacheMode", uint32_t(legacyCache))), std::memory_order_relaxed);
	for (size_t i = 0; i < nativeSamples.size(); ++i) {
		const std::string prefix = NativeRays::SamplingPolicy::signalNames[i];
		nativeCheckerboard[i].store(profile.value(prefix + "Checkerboard", false), std::memory_order_relaxed);
		nativeQuarter[i].store(profile.value(prefix + "QuarterResolution", false), std::memory_order_relaxed);
		nativeSamples[i].store(std::clamp(profile.value(NativeRays::SamplingPolicy::keys[i], NativeRays::SamplingPolicy::defaults[i]), NativeRays::SamplingPolicy::minimum[i], NativeRays::SamplingPolicy::maximum), std::memory_order_relaxed);
	}
	snowOverride.store(profile.value("SnowOverride", false), std::memory_order_relaxed);
	for (size_t i = 0; i < std::size(snowControls); ++i) {
		const auto& c = snowControls[i];
		const float v = profile.value(std::string("Snow") + c.key, c.initial);
		snowValues[i].store(std::isfinite(v) ? std::clamp(v, c.low, c.high) : c.initial, std::memory_order_relaxed);
	}
	softShadows.store(profile.value("SoftShadows", SettingsDefaults::softShadows), std::memory_order_relaxed);
	const float softness = profile.value("ShadowSoftness", SettingsDefaults::shadowSoftness);
	shadowSoftness.store(std::isfinite(softness) ? std::clamp(softness, 0.0f, 1.0f) : SettingsDefaults::shadowSoftness, std::memory_order_relaxed);
	debugRTLights.store(profile.value("DebugNativeLights", SettingsDefaults::debugRTLights), std::memory_order_relaxed);
	uint32_t unify = profile.value("RuntimeUnificationRadius", SettingsDefaults::runtimeRadius);
	uint32_t exclude = profile.value("PreparedExclusionRadius", SettingsDefaults::preparedRadius);
	runtimeUnificationRadius.store(DX12Native::SanitizeFullShadowRadius(unify), std::memory_order_relaxed);
	preparedExclusionRadius.store(DX12Native::SanitizeFullShadowRadius(exclude), std::memory_order_relaxed);
	if (!runtime) {
		runtime.emplace();
		if (legacyShadows)
			runtime->shadows.emplace();
	}
}

void DX12NativeScene::SaveSettings(json& output, const DX12NativeScene* instance)
{
	output = { { "DebugNativeLights", instance ? instance->debugRTLights.load(std::memory_order_relaxed) : SettingsDefaults::debugRTLights },
		{ "RuntimeUnificationRadius", instance ? instance->runtimeUnificationRadius.load(std::memory_order_relaxed) : SettingsDefaults::runtimeRadius },
		{ "PreparedExclusionRadius", instance ? instance->preparedExclusionRadius.load(std::memory_order_relaxed) : SettingsDefaults::preparedRadius },
		{ "StaticLightGuides", instance ? instance->staticLightGuides.load(std::memory_order_relaxed) : SettingsDefaults::staticLightGuides },
		{ "ExperimentalRayRegeneration", instance && instance->experimentalRR.load(std::memory_order_relaxed) },
		{ "NativeReconstruction", !instance || instance->nativeReconstruction.load(std::memory_order_relaxed) },
		{ "OverlapStaticVisibility", !instance || instance->overlapStatic.load(std::memory_order_relaxed) },
		{ "RadianceCacheMode", uint32_t(instance ? instance->radianceCache.load(std::memory_order_relaxed) : NativeRays::RadianceCacheMode::NativeSpatial) },
		{ "SoftShadows", instance ? instance->softShadows.load(std::memory_order_relaxed) : SettingsDefaults::softShadows },
		{ "ShadowSoftness", instance ? instance->shadowSoftness.load(std::memory_order_relaxed) : SettingsDefaults::shadowSoftness },
		{ "RTShadowsOverdrive", instance ? instance->RTShadowsOverdrive() : SettingsDefaults::overdrive } };
	for (size_t i = 0; i < NativeRays::SamplingPolicy::keys.size(); ++i) {
		const std::string prefix = NativeRays::SamplingPolicy::signalNames[i];
		output[prefix + "Checkerboard"] = instance && instance->nativeCheckerboard[i].load(std::memory_order_relaxed);
		output[prefix + "QuarterResolution"] = instance && instance->nativeQuarter[i].load(std::memory_order_relaxed);
		output[NativeRays::SamplingPolicy::keys[i]] = instance ? instance->nativeSamples[i].load(std::memory_order_relaxed) : NativeRays::SamplingPolicy::defaults[i];
	}
	for (size_t i = 0; i < std::size(shadowControls); ++i)
		output[shadowControls[i].key] = instance ? instance->shadowPolicy[i].load(std::memory_order_relaxed) : shadowControls[i].initial;
	output["CacheLogSize"] = instance ? instance->cacheLogSize.load(std::memory_order_relaxed) : 16u;
	output["AmdCacheMode"] = instance ? instance->amdCacheMode.load(std::memory_order_relaxed) : 0u;
	for (size_t i = 0; i < std::size(skyControls); ++i)
		output[skyControls[i].key] = instance ? instance->skyTuning[i].load(std::memory_order_relaxed) : skyControls[i].initial;
	output["NativeEyeAdaptation"] = instance && instance->EyeAdaptationEnabled();
	for (size_t i = 0; i < std::size(exposureControls); ++i)
		output[exposureControls[i].key] = instance ? instance->exposureTuning[i].load(std::memory_order_relaxed) : exposureControls[i].initial;
	for (size_t i = 0; i < std::size(transportControls); ++i)
		output[transportControls[i].key] = instance ? instance->transportTuning[i].load(std::memory_order_relaxed) : transportControls[i].initial;
	for (size_t i = 0; i < std::size(rayControls); ++i)
		output[rayControls[i].key] = instance ? instance->rayTuning[i].load(std::memory_order_relaxed) : rayControls[i].initial;
	for (size_t i = 0; i < std::size(cacheControls); ++i)
		output[cacheControls[i].key] = instance ? instance->cacheTuning[i].load(std::memory_order_relaxed) : cacheControls[i].initial;
	output["SnowOverride"] = instance && instance->snowOverride.load(std::memory_order_relaxed);
	for (size_t i = 0; i < std::size(snowControls); ++i)
		output[std::string("Snow") + snowControls[i].key] = instance ? instance->snowValues[i].load(std::memory_order_relaxed) : snowControls[i].initial;
}

bool DX12NativeScene::AllowsNativeSceneWork() const
{
	return globals::features::dx12Control.GetExecutionPolicy().nativeGeometry;
}

bool DX12NativeScene::CanPrepareSceneInCurrentCell() const
{
	if (globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME))
		return false;
	const auto* cell = Util::GetPlayerCell();
	return cell && AllowsNativeSceneWork();
}

bool DX12NativeScene::IsNativeFrameReady() const
{
	return runtime && !globals::game::isVR && globals::features::dx12Control.IsActive() &&
	       !globals::features::dx12Resources().IsLoading() && globals::game::graphicsState &&
	       nativeReadyFrame.load(std::memory_order_acquire) == globals::game::graphicsState->GetFrameCount();
}

void DX12NativeScene::PostPostLoad()
{
	if (!globals::game::isVR && globals::features::dx12Control.UsesNativeLLF())
		ReverseZ::InstallCameraHooks();
	// Load authored TXST parameters without enabling any TruePBR raster hooks.
	if (globals::features::dx12Control.GetExecutionPolicy().fullNative)
		globals::features::truePBR.SetupTextureSetData();
}

bool DX12NativeScene::CanPrepareNativeFrame() const
{
	return globals::features::dx12Control.IsActive() && AllowsNativeSceneWork() &&
	       IsWorldCameraContext() && !globals::game::quitGame && !globals::features::dx12Resources().IsLoading() &&
	       globals::state->startupMenuInitializationComplete.load(std::memory_order_acquire) && CanPrepareSceneInCurrentCell();
}

void DX12NativeScene::OnFrameJitterReady()
{
	if (!runtime)
		return;
	ZoneScopedN("NativeLLF::WorldJitterReady");
	if (!CanPrepareNativeFrame() || renderOwnerThread.load(std::memory_order_acquire) != GetCurrentThreadId())
		return;
	const auto frame = globals::game::graphicsState->GetFrameCount();
	TracyPlot("NativeLLF.cameraJitterFrame", int64_t(frame));
	if (shadowBackend)
		PrewarmShadowResources(frame, nativeSceneScope.load(std::memory_order_acquire));
}

void DX12NativeScene::OnWorldCameraBuilt(const DX12Native::CameraStateEntry& entry, bool jittered)
{
	if (!runtime)
		return;
	ZoneScopedN("NativeLLF::WorldCameraBuilt");
	if (!IsWorldCameraContext())
		return;
	if (!jittered && worldCameraObservation.frame == globals::game::graphicsState->GetFrameCount() &&
		worldCameraObservation.jittered)
		return;
	RecordWorldCamera(entry, jittered);
	TracyPlot("NativeLLF.cameraBuiltFrame", int64_t(worldCameraObservation.frame));
}

void DX12NativeScene::OnWorldCameraPublished()
{
	if (!runtime)
		return;
	ZoneScopedN("NativeLLF::WorldCameraPublished");
	if (!RecordPublishedWorldCamera())
		return;
	TracyPlot("NativeLLF.cameraPublishedFrame", int64_t(worldCameraObservation.frame));
	if (!CanPrepareNativeFrame() || cameraPublicationInProgress || preparingNativeFrame ||
		renderOwnerThread.load(std::memory_order_acquire) != GetCurrentThreadId() || Util::IsFirstPersonPass())
		return;
	const auto frame = globals::game::graphicsState->GetFrameCount();
	if (!FreshWorldCameraObservation(frame) || (boundCurrent && boundCurrent->frame == frame))
		return;
	struct Guard
	{
		Guard() { cameraPublicationInProgress = true; }
		~Guard() { cameraPublicationInProgress = false; }
	} guard;
	if (preparedNativeFrame != frame) {
		if (globals::features::dx12Resources().IsActive())
			globals::features::dx12Resources().PreShadowMaps();
		PrepareNativeFrame();
		if (!IsNativeFrameReady())
			return;
		NativeLLF::Get().ObserveFrame(frame);
		// Full Native retains the light inventory, not the raster shadow receiver clusters.
		if (globals::features::dx12Control.ExecutesLegacyShadows() && NativeLLF::Get().AcquireFrame(frame, false))
			NativeLLF::GetRenderer().PrepareClusters();
	}
	DispatchNativeVisibility();
}

uint32_t DX12NativeScene::EffectivePrimaryMode() const
{
	if (globals::state && globals::state->IsDeveloperMode() && primaryDiagnosticMode != DX12Native::kPrimaryDiagnosticOff)
		return primaryDiagnosticMode;
	return DX12Native::kPrimaryRendered;
}

bool DX12NativeScene::WantsPrimaryDiagnostic() const
{
	return globals::features::dx12Control.GetExecutionPolicy().fullNative && globals::state &&
		!globals::features::upscaling.IsNativeCompatibilityView();
}

namespace
{
	NativeRays::WinterInputs LoadNativeWinter(const std::string& name)
	{
		ZoneScopedN("NativeMaterials::ReadWinterSettings");
		NativeRays::WinterInputs result;
		if (!Util::IsSinglePathComponent(name))
			return result;
		const auto path = Util::PathHelpers::GetShadersPath() / "SnowCover" / (std::string(name) + ".json");
		std::error_code error;
		if (!std::filesystem::exists(path, error))
			return result;
		std::string readError;
		const auto config = Util::FileHelpers::ReadJsonFile(path, "Native Snow Cover", 0, &readError);
		if (!config)
			return result;
		try {
			const auto number = [&](const char* key, float fallback, float low, float high) {
				const auto value = config->value(key, fallback);
				return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
			};
			const bool enabled = config->value("EnableSnowCover", true);
			result.options[2] = result.options[3] = enabled ? 1.0f : 0.0f;
			result.angles[0] = number("MinAngle", 0.3f, 0.0f, 0.99f);
			result.angles[1] = number("MaxAngle", 0.9f, result.angles[0] + 0.01f, 1.0f);
			result.angles[2] = number("PeakMainAngle", 0.45f, 0.0f, 1.0f);
			result.angles[3] = number("PeakAltAngle", 0.9f, 0.0f, 1.0f);
			result.climate[1] = number("BlendSmoothness", 5000.0f, 1.0f, 10000.0f);
			result.climate[2] = number("MapZscale", 75000.0f, 0.0f, 200000.0f);
			result.climate[3] = number("UVScale", 0.5f, 0.001f, 10.0f);
			result.options[0] = number("MainSpec", 0.02f, 0.0f, 1.0f);
			result.options[1] = number("AltSpec", 0.02f, 0.0f, 1.0f);
			result.summerHeight = number("SummerHeightOffset", 20000.0f, -100000.0f, 100000.0f);
			result.winterHeight = number("WinterHeightOffset", -20000.0f, -100000.0f, 100000.0f);
			result.summerMonth = std::min(config->value("MaxSummerMonth", 6u), 11u);
			result.winterMonth = std::min(config->value("MaxWinterMonth", 0u), 11u);
			result.fade[0] = number("WeatherFadeStart", 60000.f, 0.f, 200000.f);
			result.fade[1] = std::max(result.fade[0] + 1.f, number("WeatherFadeEnd", 150000.f, 1.f, 300000.f));
			result.fade[2] = number("ObjectFadeStart", 6144.f, 0.f, 40000.f);
			result.fade[3] = std::max(result.fade[2] + 1.f, number("ObjectFadeEnd", 9192.f, 1.f, 40001.f));
			result.objectFade = number("ObjectFadeAmount", 0.f, 0.f, 1.f);
			result.glint = { number("ScreenSpaceScale", 1.2f, 1.f, 3.f), number("LogMicrofacetDensity", 33.f, 0.f, 40.f),
				number("MicrofacetRoughness", 0.15f, 0.001f, 1.f), number("DensityRandomization", 2.f, 0.001f, 5.f) };
			result.snowSpeed = number("SnowingSpeed", 1.0f, 0.0f, 100.0f);
			result.meltSpeed = number("MeltingSpeed", 1.0f, 0.0f, 100.0f);
			const auto minimum = config->value("MapMin", float2(-233472.0f, 208896.0f));
			const auto maximum = config->value("MapMax", float2(253952.0f, -176128.0f));
			const auto dx = maximum.x - minimum.x, dy = maximum.y - minimum.y;
			if (std::isfinite(dx) && std::isfinite(dy) && std::abs(dx) > 1.0f && std::abs(dy) > 1.0f)
				result.mapTransform = { 1.0f / dx, 1.0f / dy, -minimum.x / dx, -minimum.y / dy };
			const auto tint = [&](const char* key) {
				const auto value = config->value(key, float4(1, 1, 1, 1));
				const auto sane = [](float x) { return std::isfinite(x) ? std::clamp(x, 0.0f, 4.0f) : 1.0f; };
				return std::array<float, 4>{ sane(value.x), sane(value.y), sane(value.z), std::min(sane(value.w), 1.0f) };
			};
			result.mainTint = tint("MainTint");
			result.altTint = tint("AltTint");
			const auto asset = [&](std::string_view base, std::string_view suffix) {
				if (base.empty())
					return std::string{};
				auto source = Util::ToGameAssetPath(std::string(base) + std::string(suffix));
				if (source.starts_with(NativeTextures::kNativeSnowAssetPrefix))
					return Util::IsValidGameAssetPath(source, "shaders", ".dds") ? source : std::string{};
				source = Util::NormalizeTexturePath(source);
				return Util::IsValidTexturePath(source) ? source : std::string{};
			};
			const auto main = config->value("MainTexture", std::string{});
			const auto alt = config->value("AltTexture", std::string{});
			constexpr std::array suffixes{ ".dds", "_n.dds", "_rmaos.dds" };
			for (size_t i = 0; i < suffixes.size(); ++i) {
				result.textures[i] = asset(main.empty() ? "shaders\\snowcover\\default\\main" : main, suffixes[i]);
				result.textures[i + 3] = asset(alt, suffixes[i]);
			}
			result.textures[6] = asset(config->value("MapTexture", std::string{}), ".dds");
		} catch (const std::exception& e) {
			logger::warn("[Native Snow Cover] Invalid world settings: {}", e.what());
			return {};
		}
		return result;
	}
}

namespace
{
	float EnvironmentValue(float value, float fallback)
	{
		return std::isfinite(value) ? std::max(value, 0.f) : fallback;
	}

	// The sky and lighting constants are authored colors. DDS SRVs already
	// decode sRGB, so decode only their tints here, once per frame.
	float WeatherLinear(float x)
	{
		x = EnvironmentValue(x, 0.f);
		return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
	}

	std::array<float, 4> WeatherColorLinear(const RE::NiColor& color)
	{
		return { WeatherLinear(color.red), WeatherLinear(color.green), WeatherLinear(color.blue), 1.f };
	}

	// Prepared references already exclude sky statics. Apply the same rule
	// to live observations, including effect quads attached to the sky root.
	bool IsSkySurface(RE::BSGeometry& geometry, RE::TESObjectREFR* owner)
	{
		if (owner) {
			const auto* base = owner->GetBaseObject();
			const auto* object = base ? base->As<RE::TESObjectSTAT>() : nullptr;
			if (object && object->IsSkyObject())
				return true;
			if (owner->IsActor() || object)
				return false;
		}
		const auto* sky = globals::game::sky;
		if (!sky) return false;
		uint32_t depth = 0;
		for (RE::NiAVObject* node = &geometry; node && depth++ < NativeGeometry::kSceneOwnerDepth; node = node->parent) {
			if (node == sky->root.get() || node == sky->moonsRoot.get())
				return true;
		}
		return false;
	}

	uint32_t SkyBlendState(RE::BSGeometry& geometry)
	{
		const auto* alpha = geometry.GetGeometryRuntimeData().alphaProperty.get();
		uint32_t flags = NativeMaterials::BlendCode(alpha);
		if (alpha && alpha->GetAlphaTesting()) {
			flags |= uint32_t(alpha->alphaThreshold) << 8u;
			flags |= ((uint32_t(alpha->alphaFlags) >> 10u) & 7u) << 16u;
		}
		return flags;
	}

	// Keep the filenames for one five-cell neighborhood. Only the texture
	// catalog does file I/O, and only if a published mesh requests flow.
	void CaptureFlowGrid(NativeRays::EnvironmentInputs& environment, NativeRays::WeatherInputs& weather, const RE::TESWorldSpace* world,
		std::shared_ptr<const NativeRays::WaterFlowGrid>& cached)
	{
		using Grid = NativeRays::WaterFlowGrid;
		for (unsigned level = 0; level < 8 && world && world->parentWorld &&
			world->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseWaterData); ++level)
			world = world->parentWorld;
		if (!world || !globals::game::shadowState)
			return;
		const auto eye = Util::GetEyePosition(0);
		if (!std::isfinite(eye.x) || !std::isfinite(eye.y) || std::abs(eye.x) > 134217728.f || std::abs(eye.y) > 134217728.f)
			return;
		int32_t x, y;
		Util::WorldToCell(eye, x, y);
		const auto left = x - Grid::Side / 2, bottom = y - Grid::Side / 2;
		// Height comes from the live cells even when a flow DDS is missing.
		static_assert(Grid::Side == 5);
		weather.waterGrid = { float(left), float(bottom), float(Grid::Side), 0.f };
		for (int32_t row = 0; row < Grid::Side; ++row)
			for (int32_t col = 0; col < Grid::Side; ++col) {
				const float offset = Util::TryGetWaterData((col - Grid::Side / 2) * 4096.f, (row - Grid::Side / 2) * 4096.f).w;
				const float height = offset + eye.z;
				weather.waterHeights[row * Grid::Side + col] = std::isfinite(height) && std::abs(height) < 1e9f ? height : -1e9f;
			}
		if (!cached || cached->world != world->GetFormID() || cached->left != left || cached->bottom != bottom) {
			const auto* file = world->GetFile(0);
			if (!file || file->GetFilename().empty())
				return;
			auto grid = std::make_shared<Grid>();
			grid->world = world->GetFormID();
			grid->left = left;
			grid->bottom = bottom;
			for (int32_t row = 0; row < Grid::Side; ++row)
				for (int32_t col = 0; col < Grid::Side; ++col)
					grid->paths[row * Grid::Side + col] = Util::NormalizeTexturePath(
						std::format(R"(textures\water\{}\flow.{}.{}.dds)", file->GetFilename(), left + col, bottom + row));
			cached = std::move(grid);
		}
		environment.flow = cached;
	}

	void CaptureWaterEnvironment(NativeRays::EnvironmentInputs& environment)
	{
		const auto* player = globals::game::player;
		if (!player || !globals::game::shadowState || !player->loadedData)
			return;
		auto eye = Util::GetEyePosition(0);
		const auto* water = [](const auto& data) -> const RE::TESWaterForm* {
			if constexpr (requires { data.currentWaterType; }) return data.currentWaterType;
			return nullptr;
		}(*player->loadedData);
		if (!water && globals::game::tes) {
			if (auto* cell = globals::game::tes->GetCell(eye))
				if (const auto* extra = cell->extraList.GetByType<RE::ExtraCellWaterType>())
					water = extra->water;
			if (const auto* world = globals::game::tes->GetRuntimeData2().worldSpace; !water && world)
				water = world->worldWater;
		}
		if (!water)
			return;
		// Copy the engine's integrated scroll, preserving pause and time scale.
		// Match each layer by texture before applying the cell's motion to a hit.
		for (size_t i = 0; i < environment.waterNormals.size(); ++i) {
			const auto& scroll = water->texScroll[i];
			const auto* name = water->noiseTextures[i].textureName.c_str();
			if (!name || !*name || !std::isfinite(scroll.red) || !std::isfinite(scroll.green))
				continue;
			auto path = Util::NormalizeTexturePath(name);
			if (!Util::IsValidTexturePath(path) || path.starts_with(NativeTextures::kDummyPrefix))
				continue;
			environment.waterNormals[i] = std::move(path);
			environment.waterMotion[i] = { std::fmod(scroll.red, 1.f), std::fmod(scroll.green, 1.f),
				water->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap) ? 1.f : 0.f,
				EnvironmentValue(water->data.flowmapScale, 0.f) };
		}
		if (const auto* name = water->noiseTextures[3].textureName.c_str(); name && *name) {
			auto path = Util::NormalizeTexturePath(name);
			if (Util::IsValidTexturePath(path) && !path.starts_with(NativeTextures::kDummyPrefix))
				environment.flowNormal = std::move(path);
		}
		if (player->loadedData->underwaterCount <= 0)
			return;
		const float depth = globals::game::player->GetWaterHeight() - eye.z;
		if (!std::isfinite(depth) || depth <= 0.f)
			return;
		const auto& data = water->data;
		const auto& color = data.deepWaterColor;
		environment.submergedColor = { color.red / 255.f, color.green / 255.f, color.blue / 255.f, depth };
		const float nearFog = EnvironmentValue(data.underwaterFogDistNear, 0.f);
		environment.submergedRange = { nearFog, std::max(nearFog + 1.f, EnvironmentValue(data.underwaterFogDistFar, 2048.f)),
			std::min(1.f, EnvironmentValue(data.underwaterFogAmount, 1.f)), 0.f };
	}

	void CaptureCelestialLayers(NativeRays::EnvironmentInputs& environment, RE::Sky& sky, NativeRays::SkyDomeCache& domes)
	{
		if (!sky.root)
			return;
		domes.BeginFrame();
		const auto texturePath = [](const char* path) {
			if (!path || !*path) return std::string{};
			auto normalized = Util::NormalizeTexturePath(path);
			return Util::IsValidTexturePath(normalized) && !normalized.starts_with(NativeTextures::kDummyPrefix) ?
				normalized : std::string{};
		};
		const auto baseMap = [&](auto* property) -> std::string {
			if (!property) return {};
			if constexpr (requires { property->GetBaseTexture()->name.c_str(); }) {
				const auto& bound = property->GetBaseTexture();
				return texturePath(bound ? bound->name.c_str() : nullptr);
			}
			return {};
		};
		const auto captureDisc = [&](size_t i, RE::BSGeometry* geometry, const RE::NiPoint3& direction) {
			if (!geometry || geometry->GetAppCulled())
				return;
			auto* property = skyrim_cast<RE::BSSkyShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get());
			if (!property) return;
			const auto& color = property->kBlendColor;
			const float radius = Util::GetBillboardHalfTan(geometry, sky.root->world.translate, 0.f);
			if (!(radius > 0.f && color.alpha > 0.f) || !std::isfinite(radius)) return;
			environment.disc[i] = { direction.x, direction.y, direction.z, radius };
			environment.tint[i] = { WeatherLinear(color.red), WeatherLinear(color.green), WeatherLinear(color.blue),
				std::clamp(EnvironmentValue(color.alpha, 0.f), 0.f, 1.f) };
			environment.discModes[i] = SkyBlendState(*geometry);
			environment.textures[i] = baseMap(property);
		};
		if (sky.sun && Util::GetSunVisibility() > 0.f)
			captureDisc(0, sky.sun->sunBase.get(), Util::GetSunDirection());
		const auto captureMoon = [&](size_t i, const RE::Moon* moon) {
			if (moon && moon->root && !moon->root->GetAppCulled() && moon->moonNode && !moon->moonNode->GetAppCulled())
				captureDisc(i, moon->moonMesh.get(), Util::GetMoonDirection(moon));
		};
		captureMoon(1, sky.masser);
		captureMoon(2, sky.secunda);
		if (sky.stars && sky.stars->stars && sky.stars->alpha > 0.f) {
			environment.sky[0] = sky.stars->alpha;
			const auto& rotation = sky.stars->stars->world.rotate.entry;
			const auto& stars = sky.skyColor[RE::TESWeather::ColorTypes::kStars];
			const std::array<float, 3> tint{ stars.red, stars.green, stars.blue };
			for (size_t i = 0; i < 3; ++i)
				environment.starBasis[i] = { rotation[0][i], rotation[1][i], rotation[2][i], WeatherLinear(tint[i]) };
			Util::ForEachGeometryWhile(sky.stars->stars.get(), [&](RE::BSGeometry* geometry) {
				if (geometry && !geometry->GetAppCulled())
					environment.textures[3] = baseMap(skyrim_cast<RE::BSSkyShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get()));
				if (geometry && !environment.textures[3].empty())
					environment.stars = domes.Capture(0, *geometry, sky.root->world.translate);
				return environment.textures[3].empty();
			});
		}
		const auto* weather = sky.currentWeather;
		environment.sky[2] = sky.lastWeather ? std::min(EnvironmentValue(sky.currentWeatherPct, 1.f), 1.f) : 1.f;
		const auto aerosol = [](const RE::TESWeather* state) {
			using Flag = RE::TESWeather::WeatherDataFlag;
			if (!state) return 1.f;
			if (state->data.flags.any(Flag::kSnow, Flag::kRainy)) return 2.f;
			return state->data.flags.any(Flag::kCloudy) ? 1.35f : 1.f;
		};
		environment.sky[1] = std::lerp(aerosol(sky.lastWeather), aerosol(weather), environment.sky[2]);
		if (!weather || !sky.clouds)
			return;
		const auto layers = std::min<uint32_t>(uint32_t(std::size(sky.clouds->clouds)), sky.clouds->numLayers);
		environment.clouds.reserve(layers);
		const double hours = globals::game::calendar ? globals::game::calendar->GetHoursPassed() : -1.0;
		const auto enabled = [](const RE::TESWeather* source, uint32_t slot) {
			return source && slot < 32u && !(source->cloudLayerDisabledBits & (1u << slot));
		};
		uint32_t usedSlots = 0;
		for (uint32_t i = 0; i < layers; ++i) {
			auto* geometry = sky.clouds->clouds[i].get();
			if (!geometry || geometry->GetAppCulled()) continue;
			auto* property = skyrim_cast<RE::BSSkyShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get());
			if (!property || !(property->kBlendColor.alpha > 0.f)) continue;
			NativeRays::EnvironmentInputs::Cloud layer;
			const auto& tint = property->kBlendColor;
			layer.color = { WeatherLinear(tint.red), WeatherLinear(tint.green),
				WeatherLinear(tint.blue), std::min(EnvironmentValue(tint.alpha, 0.f), 1.f) };
			// Live properties carry the actual TEXLERP pairing and fraction. Weather
			// paths remain authoritative when either source was replaced by a dummy.
			const auto authored = property->usCloudLayer;
			const uint32_t slot = authored < 32u && !(usedSlots & (1u << authored)) ? authored : i;
			usedSlots |= 1u << slot;
			const bool currentEnabled = enabled(weather, slot);
			const bool previousEnabled = environment.sky[2] < 1.f && enabled(sky.lastWeather, slot);
			if (!currentEnabled && !previousEnabled) continue;
			if (currentEnabled) layer.texture = texturePath(weather->cloudTextures[slot].textureName.c_str());
			if (previousEnabled) layer.previous = texturePath(sky.lastWeather->cloudTextures[slot].textureName.c_str());
			layer.blend = environment.sky[2];
			const auto* from = previousEnabled ? sky.lastWeather : weather;
			const auto* to = currentEnabled ? weather : from;
			layer.uv = domes.CloudOffset(slot, hours, {
				std::lerp(double(from->cloudLayerSpeedX[slot]), double(to->cloudLayerSpeedX[slot]), double(layer.blend)),
				std::lerp(double(from->cloudLayerSpeedY[slot]), double(to->cloudLayerSpeedY[slot]), double(layer.blend)) });
			layer.uv[2] = float(SkyBlendState(*geometry));
			const auto base = baseMap(property);
			const auto blend = texturePath(property->pBlendTexture ? property->pBlendTexture->name.c_str() : nullptr);
			if (currentEnabled && previousEnabled && !base.empty() && !blend.empty() && base != blend && std::isfinite(property->fBlendValue)) {
				// Store base in the second binding and interpolate towards the blend map.
				layer.previous = base;
				layer.texture = blend;
				layer.blend = std::clamp(property->fBlendValue, 0.f, 1.f);
			} else if (currentEnabled && layer.texture.empty()) {
				layer.texture = base;
			}
			if (layer.texture.empty() && layer.previous.empty()) continue;
			layer.projection = domes.Capture(i + 1u, *geometry, sky.root->world.translate);
			environment.clouds.push_back(std::move(layer));
		}
	}
}

void DX12NativeScene::OfferPrimaryDiagnostic(const std::shared_ptr<const DX12Native::NativeCameraSnapshot>& camera, DXGI_FORMAT format, bool required)
{
	ZoneScopedN("DX12.Engine.OfferPrimaryDiagnostic");
	if (!WantsPrimaryDiagnostic() || globals::features::dx12Resources().IsLoading() ||
		(!required && renderOwnerThread.load(std::memory_order_acquire) != GetCurrentThreadId()))
		return;
	if (!camera || (!backend && (!required || !EnsureGeometryBackend())))
		return;
	const auto location = Util::GetPlayerSpatialLocation();
	const auto scope = location && location->cell ? (location->worldspace ? location->worldspace->GetFormID() : location->cell->GetFormID()) : 0u;
	auto scene = GetPublishedScene();
	if (!scope || (scene && scene->scope != scope))
		scene.reset();
	const auto mode = EffectivePrimaryMode();
	const bool complete = !scope || !characterCasters ||
		characterCasters->HarvestForRendering(*backend, camera->identity.frame, scope, required, mode == DX12Native::kPrimaryRendered);
	// Start only camera-dependent static traversal. Animation, late inputs,
	// lighting, training and composition remain owned by the final offer.
	if (!required) {
		if (scene && overlapStatic.load(std::memory_order_relaxed) && IsNativeFrameReady() &&
			mode == DX12Native::kPrimaryRendered)
			primaryVisibility.PrefetchStatic(camera, std::move(scene), format);
		return;
	}
	TracyPlot("DX12.Characters.IncompleteScene", int64_t(!complete));
	if (!complete) {
		// Give visibility a chance to release retired BLAS references even
		// during a miss. Keep partial scene data out of color and history.
		primaryVisibility.Offer(*backend, camera, {}, {}, format, mode, {}, {});
		return;
	}
	auto characters = scope && characterCasters ? characterCasters->Get(camera->identity.frame, scope) : GetPublishedCharacters();
	if (!scope || (characters && !characters->Submitted(camera->identity.frame, scope)))
		characters.reset();
	NativeTextures::DiffuseResolver diffuse;
	if (mode != DX12Native::kPrimaryDiagnosticClear)
		if (auto* catalog = globals::features::dx12Control.GetNativeTextures())
			diffuse = catalog->CaptureDiffuseResolver();
	NativeRays::LightingInputs lighting;
	for (size_t i = 0; i < lighting.shadowPolicy.size(); ++i)
		lighting.shadowPolicy[i] = shadowPolicy[i].load(std::memory_order_relaxed);
	lighting.nativeReconstruction = nativeReconstruction.load(std::memory_order_relaxed);
	lighting.amdRayRegeneration = lighting.nativeReconstruction && experimentalRR.load(std::memory_order_relaxed);
	for (size_t i = 0; i < lighting.transportTuning.size(); ++i)
		lighting.transportTuning[i] = transportTuning[i].load(std::memory_order_relaxed);
	lighting.eyeAdaptation = EyeAdaptationEnabled();
	for (size_t i = 0; i < lighting.exposureTuning.size(); ++i)
		lighting.exposureTuning[i] = exposureTuning[i].load(std::memory_order_relaxed);
	for (size_t i = 0; i < lighting.rayTuning.size(); ++i)
		lighting.rayTuning[i] = rayTuning[i].load(std::memory_order_relaxed);
	for (size_t i = 0; i < lighting.cacheTuning.size(); ++i)
		lighting.cacheTuning[i] = cacheTuning[i].load(std::memory_order_relaxed);
	lighting.cacheLogSize = cacheLogSize.load(std::memory_order_relaxed);
	lighting.cacheReset = cacheReset.load(std::memory_order_relaxed);
	lighting.amdCacheMode = amdCacheMode.load(std::memory_order_relaxed);
	lighting.measureCache = measureCache.load(std::memory_order_relaxed);
	lighting.radianceCache = NativeRays::EffectiveCacheMode(radianceCache.load(std::memory_order_relaxed), NativeRays::kAmdRadianceCacheImplemented);
	for (size_t i = 0; i < nativeSamples.size(); ++i) {
		lighting.sampling.counts[i] = nativeSamples[i].load(std::memory_order_relaxed);
		lighting.sampling.checkerboard[i] = lighting.nativeReconstruction && nativeCheckerboard[i].load(std::memory_order_relaxed);
		lighting.sampling.quarter[i] = lighting.nativeReconstruction && nativeQuarter[i].load(std::memory_order_relaxed);
	}
	for (size_t signal = 2; signal < 4; ++signal) {
		if (lighting.sampling.counts[signal - 1] == 0) {
			lighting.sampling.checkerboard[signal] = false;
			lighting.sampling.quarter[signal] = false;
		}
	}
	if (lighting.sampling.counts[1] == 0)
		lighting.radianceCache = NativeRays::RadianceCacheMode::Off;
	lighting.cacheOverlay = cacheOverlay.load(std::memory_order_relaxed) && lighting.radianceCache != NativeRays::RadianceCacheMode::Off;
	if (mode == DX12Native::kPrimaryRendered) {
		{
			std::scoped_lock lock(particleMutex);
			if (particleFrame.frame == camera->identity.frame && particleFrame.scope == scope && particleFrame.count)
				lighting.particles = std::make_shared<const NativeRays::ParticleFrame>(std::exchange(particleFrame, NativeRays::ParticleFrame{}));
		}
		lighting.inventory = NativeLLF::Get().GetLatest();
		if (lighting.inventory && lighting.inventory->scope != scope)
			lighting.inventory.reset();
		const auto* manager = globals::game::smState;
		const bool exterior = !Util::IsInterior();
		CaptureWaterEnvironment(lighting.environment);
		if (exterior && location && scope)
			CaptureFlowGrid(lighting.environment, lighting.weather, location->worldspace, nativeFlow);
		lighting.environment.waterTime = globals::state ? EnvironmentValue(globals::state->timer, 0.f) : 0.f;
		const auto now = std::chrono::steady_clock::now().time_since_epoch();
		lighting.surfaceEnvironment[0] = float(std::fmod(std::chrono::duration<double>(now).count(), 6.283185307179586));
		lighting.surfaceEnvironment[3] = exterior ? 1.0f : 0.0f;
		const bool winterChanged = scope != nativeWinterScope;
		if (winterChanged) {
			pendingWinter.reset();
			requestWinter = exterior && scope;
			nativeWinter = {};
			nativeWinterScope = scope;
			nativeSnowHours = -1.0f;
			nativeWeatherSnow = 0.0f;
		}
		// Only the editor ID requires engine access. Each scope owns its own
		// mailbox, so a late completion can never replace the next world's data.
		if (requestWinter) {
			if (const auto scheduler = DX12::GetTaskScheduler()) {
				auto request = std::make_shared<WinterRequest>();
				std::string name{ Util::GetCurrentWorldspaceOrCellEditorID() };
				if (scheduler->TrySubmit(DX12::TaskLane::SceneDecode, [request, name = std::move(name)] {
					if (request.use_count() == 1)
						return;
					try {
						request->result = LoadNativeWinter(name);
					} catch (const std::exception& e) {
						logger::warn("[Native Snow Cover] Unable to read world settings: {}", e.what());
					}
					request->ready.store(true, std::memory_order_release);
				})) {
					pendingWinter = std::move(request);
					requestWinter = false;
				}
			}
		}
		if (pendingWinter && pendingWinter->ready.load(std::memory_order_acquire)) {
			nativeWinter = std::move(pendingWinter->result);
			pendingWinter.reset();
		} else if (pendingWinter && pendingWinter.use_count() == 1) {
			// A loading transition may cancel a queued decode before it runs.
			requestWinter = !pendingWinter->ready.load(std::memory_order_acquire);
		}
		lighting.winter = nativeWinter;
		const bool overrideSnow = snowOverride.load(std::memory_order_relaxed);
		if (overrideSnow) {
			for (size_t i = 0; i < 4; ++i)
				lighting.winter.angles[i] = snowValues[i].load(std::memory_order_relaxed);
			lighting.winter.angles[1] = std::max(lighting.winter.angles[1], lighting.winter.angles[0] + 0.01f);
			lighting.winter.climate[3] = snowValues[4].load(std::memory_order_relaxed);
			lighting.winter.options[0] = snowValues[5].load(std::memory_order_relaxed);
			lighting.winter.options[1] = snowValues[6].load(std::memory_order_relaxed);
		}
		auto& cover = globals::features::snowCover;
		if (!cover.settings.Enable && !overrideSnow)
			lighting.winter.options[2] = lighting.winter.options[3] = 0.f;
		auto& weatherInputs = lighting.weather;
		// The engine-owned weather transition and character drying clock are
		// sampled here. The visibility worker only sees immutable frame data.
		auto rain = globals::features::wetnessEffects.GetCommonBufferData();
		static_assert(sizeof(rain) == sizeof(weatherInputs.wetness));
		if (!exterior) rain.Raining = rain.Wetness = rain.PuddleWetness = 0.f;
		auto& wet = rain.settings;
		wet.ShoreRange = std::max(wet.ShoreRange, 1u);
		wet.PuddleRadius = std::max(wet.PuddleRadius, 0.001f);
		wet.PuddleMaxAngle = std::clamp(wet.PuddleMaxAngle, 0.001f, 0.99999f);
		wet.PuddleMinWetness = std::clamp(wet.PuddleMinWetness, 0.f, 0.99999f);
		wet.RippleBreadth = std::max(wet.RippleBreadth, 0.001f);
		std::memcpy(weatherInputs.wetness.data(), &rain, sizeof(rain));
		weatherInputs.fade = nativeWinter.fade;
		weatherInputs.glint = nativeWinter.glint;
		weatherInputs.roof = { cover.settings.RooftopSnow, cover.settings.RooftopHeight, cover.settings.RooftopExposure, nativeWinter.objectFade };
		const auto melt = cover.CaptureNativeFireMelt(exterior && (lighting.winter.options[2] > 0.f || lighting.winter.options[3] > 0.f), winterChanged);
		const auto fireCount = std::min(uint32_t(melt.Count), uint32_t(weatherInputs.fires.size()));
		weatherInputs.melt = { float(fireCount), melt.Strength, melt.RadiusScale, 0.f };
		for (uint32_t i = 0; i < fireCount; ++i) {
			const auto& sphere = melt.Spheres[i];
			weatherInputs.fires[i] = { sphere.x, sphere.y, sphere.z, sphere.w };
		}
		if (exterior && globals::game::sky && globals::game::calendar) {
			const auto* weather = globals::game::sky->currentWeather;
			const bool snowing = weather && weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow);
			const bool raining = weather && !snowing && weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy);
			const float hours = globals::game::calendar->GetHoursPassed();
			if (std::isfinite(hours)) {
				const float elapsed = nativeSnowHours < 0.0f ? 0.0f : std::max(hours - nativeSnowHours, 0.0f);
				nativeWeatherSnow = SnowCoverMath::Accumulate(nativeWeatherSnow, elapsed, snowing, raining, nativeWinter.snowSpeed, nativeWinter.meltSpeed);
				nativeSnowHours = hours;
			}
			lighting.winter.climate[0] = SnowCoverMath::SeasonalAltitude(Util::GetFractionalGameMonth(*globals::game::calendar),
				nativeWinter.summerMonth, nativeWinter.winterMonth, nativeWinter.summerHeight, nativeWinter.winterHeight) -
				globals::features::snowCover.settings.SnowHeightOffset;
			lighting.surfaceEnvironment[1] = std::clamp(nativeWeatherSnow * (overrideSnow ? snowValues[7].load(std::memory_order_relaxed) : 1.0f),
				-SnowCoverMath::MaxWeatherAccumulation, SnowCoverMath::MaxWeatherAccumulation);
			lighting.surfaceEnvironment[2] = weather ? Util::GetPrecipitationIntensity(weather) : 0.0f;
		}
		const auto& probes = globals::features::skylighting.settings;
		const bool wetSurfaces = wet.EnableWetnessEffects &&
			std::max({ rain.Raining, rain.Wetness, rain.PuddleWetness, rain.CharacterImpactIntensity, rain.CharacterRetainedWetness }) > 0.f;
		if (exterior && probes.EnableSkylighting &&
			(wetSurfaces || lighting.winter.options[2] > 0.f || (lighting.winter.options[3] > 0.f && lighting.surfaceEnvironment[1] != 0.f))) {
			const auto dims = Skylighting::GetProbeArrayDims(probes.ProbeGridQuality);
			lighting.weatherField = { dims[0], probes.EnableIncrementalProbeUpdates ? probes.StableSliceCount : dims[2],
				probes.EnableReducedUpdateFrequency ? probes.OcclusionUpdateInterval : 1u,
				probes.EnableReducedUpdateFrequency ? probes.ProbeUpdateInterval : 1u,
				probes.ProbeArrayWorldSizeCells * Skylighting::Settings::kWorldCellSize, probes.MaxZenith };
		}
		if (manager) {
			const auto& transform = manager->directionalAmbientTransform;
			const auto& m = transform.rotate;
			const auto& t = transform.translate;
			// Match State's six DALC directions before fitting linear first-order
			// coefficients. Decoding signed derivatives individually loses hue.
			const float center[]{ t.x, t.y, t.z };
			float* slopes[]{ lighting.ambientX.data(), lighting.ambientY.data(), lighting.ambientZ.data() };
			lighting.ambient = { 0.f, 0.f, 0.f, exterior ? 1.f : 0.f };
			for (size_t c = 0; c < 3; ++c) {
				for (size_t axis = 0; axis < 3; ++axis) {
					const float positive = WeatherLinear(center[c] + m.entry[c][axis]);
					const float negative = WeatherLinear(center[c] - m.entry[c][axis]);
					lighting.ambient[c] += (positive + negative) / 6.f;
					slopes[axis][c] = (positive - negative) * 0.5f;
				}
			}
		}
		// The engine's interpolated fog remains valid when an interior hides the sky.
		if (const auto* sky = globals::game::sky; sky && std::isfinite(sky->fogNear) && std::isfinite(sky->fogFar) &&
			sky->fogFar > std::max(0.f, sky->fogNear) && std::isfinite(sky->fogClamp) && sky->fogClamp > 0.f) {
			const auto fogColor = [&](auto index) {
				return WeatherColorLinear(sky->skyColor[static_cast<uint32_t>(index)]);
			};
			lighting.fogNearColor = fogColor(RE::TESWeather::ColorTypes::kFogNear);
			lighting.fogFarColor = fogColor(RE::TESWeather::ColorTypes::kFogFar);
			lighting.fogParameters = { std::max(0.f, sky->fogNear), sky->fogFar,
				std::isfinite(sky->fogPower) ? sky->fogPower : 1.f, std::min(sky->fogClamp, 1.f) };
		}
		if (exterior) {
			const auto* sun = manager && manager->shadowSceneNode[0] ? manager->shadowSceneNode[0]->GetRuntimeData().sunLight : nullptr;
			if (auto* directional = sun ? skyrim_cast<RE::NiDirectionalLight*>(sun->light.get()) : nullptr) {
				const auto& data = directional->GetLightRuntimeData();
				const auto& direction = directional->GetWorldDirection();
				lighting.sunDirection = { -direction.x, -direction.y, -direction.z, 0 };
				// State.cpp applies image-space sunlight scale before Color::DirectionalLight.
				// Its pi factor converts Skyrim's Lambert response to irradiance.
				auto* image = RE::ImageSpaceManager::GetSingleton();
				const float gain = EnvironmentValue(data.fade, 0.f) *
					(image ? EnvironmentValue(image->GetImageSpaceData().baseData.hdr.sunlightScale, 1.f) : 1.f);
				const auto solar = [gain](float channel) { return std::numbers::pi_v<float> * WeatherLinear(channel * gain); };
				lighting.sunColor = { solar(data.diffuse.red), solar(data.diffuse.green), solar(data.diffuse.blue), 0.f };
			}
			if (auto sky = globals::game::sky; sky && !sky->flags.any(RE::Sky::Flags::kHideSky)) {
				// Sky owns already-interpolated weather/time-of-day colors. Capture the
				// values, not mutable weather pointers, before submitting the native job.
				const auto color = [&](auto index) {
					return WeatherColorLinear(sky->skyColor[index]);
				};
				using WeatherColor = RE::TESWeather::ColorTypes;
				for (size_t i = 0; i < skyTuning.size(); ++i)
					lighting.environment.skyTuning[i] = skyTuning[i].load(std::memory_order_relaxed);
				lighting.environment.sunGlare = color(WeatherColor::kSunGlare);
				lighting.environment.moonGlare = color(WeatherColor::kMoonGlare);
				lighting.skyUpper = color(WeatherColor::kSkyUpper);
				lighting.skyLower = color(WeatherColor::kSkyLower);
				lighting.skyHorizon = color(WeatherColor::kHorizon);
				lighting.environment.waterMultiplier = color(WeatherColor::kWaterMultiplier);
				CaptureCelestialLayers(lighting.environment, *sky, skyDomeCache);
				const auto& disc = lighting.environment.tint[0];
				lighting.skySunColor = { disc[0] * disc[3], disc[1] * disc[3], disc[2] * disc[3], disc[3] };
			} else {
				lighting.ambient[3] = 0.0f;
			}
		}
	}
	primaryVisibility.Offer(*backend, camera, std::move(scene), std::move(characters), format, mode, std::move(diffuse), std::move(lighting));
}

void DX12NativeScene::PublishPrimaryDiagnostic(const DX12Native::NativeCameraSnapshot& camera, NativeComposite::Composite& composite)
{
	if (WantsPrimaryDiagnostic())
		if (auto output = primaryVisibility.Take(camera, EffectivePrimaryMode()))
			composite.Publish(std::move(*output));
}

void DX12NativeScene::PrepareLoadingScene(std::shared_ptr<const DX12::Grid> grid)
{
	if (!runtime)
		return;
	ApplyPendingLoadingReset();
	if (!grid || !globals::features::dx12Resources().IsLoading() || !globals::features::dx12Control.IsActive() || !AllowsNativeSceneWork() ||
		!globals::d3d::device || !globals::d3d::context ||
		!std::ranges::any_of(grid->resident, [](const auto& tile) { return tile && !tile->shapes.empty(); }))
		return;
	nativeSessionStarted = true;
	if (runtime->acceleration.Start(globals::d3d::device, globals::d3d::context, globals::features::dx12Control.GetExecutionPolicy().fullNative))
		runtime->acceleration.RequestStaged(std::move(grid));
}

bool DX12NativeScene::EnsureGeometryBackend()
{
	if (!backend) {
		std::string reason;
		backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
		if (!backend) {
			const auto previous = backendFailure.load(std::memory_order_acquire);
			if (!previous || *previous != reason) {
				logger::error("[DX12NativeScene] Native graphics backend unavailable: {}", reason);
				backendFailure.store(std::make_shared<const std::string>(std::move(reason)), std::memory_order_release);
			}
			return false;
		}
		backendFailure.store(nullptr, std::memory_order_release);
	}
	return true;
}

bool DX12NativeScene::EnsureShadowBackend()
{
	if (!globals::features::dx12Control.ExecutesLegacyShadows())
		return false;
	if (shadowBackend)
		return true;
	if (!EnsureGeometryBackend())
		return false;
	auto native = *backend;
	D3D12_COMMAND_QUEUE_DESC desc{};
	desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
	D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY priority{ desc.Type, D3D12_COMMAND_QUEUE_PRIORITY_HIGH, FALSE };
	if (SUCCEEDED(native.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY, &priority, sizeof(priority))) &&
		priority.PriorityForTypeIsSupported)
		desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
	winrt::com_ptr<ID3D12CommandQueue> queue;
	HRESULT hr = native.d3d12Device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.put()));
	if (FAILED(hr) && desc.Priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) {
		desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
		hr = native.d3d12Device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.put()));
	}
	if (SUCCEEDED(hr)) {
		queue->SetName(L"NativeLLF::SurfaceShadowQueue");
		native.commandQueue = std::move(queue);
	} else {
		logger::warn("[DX12NativeScene] Dedicated compute queue unavailable; using direct queue for native visibility");
	}
	shadowBackend = std::move(native);
	return true;
}

void DX12NativeScene::PumpNativeTextures()
{
	if (auto* textures = globals::features::dx12Control.GetNativeTextures())
		textures->Pump(backend ? backend->d3d12Device.get() : nullptr, backend ? backend->commandQueue.get() : nullptr);
}

void DX12NativeScene::PreShadowMaps()
{
	if (!runtime)
		return;
	ZoneScopedN("NativeLLF::PreShadowMapsBoundary");
	if (!globals::game::isVR && globals::features::dx12Control.UsesNativeLLF())
		renderOwnerThread.store(GetCurrentThreadId(), std::memory_order_release);
	PrepareNativeFrame();
}

DX12Native::ShadowTraceControls DX12NativeScene::ShadowControls(bool overdrive) const
{
	return {
		.reach = DX12Native::StaticShadowReach(overdrive),
		.staticLightGuides = staticLightGuides.load(std::memory_order_relaxed),
		.softness = softShadows.load(std::memory_order_relaxed) ? shadowSoftness.load(std::memory_order_relaxed) : 0.0f
	};
}

void DX12NativeScene::PrewarmShadowResources(uint32_t frame, uint32_t scope)
{
	if (!globals::features::dx12Control.ExecutesLegacyShadows() || !shadowBackend || !scope || !globals::state)
		return;
	const auto viewport = Util::ConvertToDynamic(globals::state->screenSize);
	const auto inventory = NativeLLF::Get().GetLatest();
	runtime->shadows->Prepare(*shadowBackend, std::isfinite(viewport.x) && viewport.x > 0.0f ? uint32_t(viewport.x) : 0u,
		std::isfinite(viewport.y) && viewport.y > 0.0f ? uint32_t(viewport.y) : 0u,
		inventory && inventory->scope == scope ? inventory : nullptr, frame);
	if (inventory && inventory->scope == scope) {
		const auto controls = ShadowControls(inventory->rtShadowsOverdrive);
		runtime->shadows->PrewarmStaticGuides(*shadowBackend, runtime->acceleration.GetScene(), inventory, frame, controls);
	}
}

void DX12NativeScene::PrepareNativeFrame()
{
	ZoneScopedN("DX12.Engine.PrepareNativeFrame");
	if (!runtime)
		return;
	if (preparingNativeFrame)
		return;
	struct Guard
	{
		bool& active;
		Guard(bool& value) : active(value) { active = true; }
		~Guard() { active = false; }
	} guard{ preparingNativeFrame };
	if (globals::game::isVR || !globals::features::dx12Control.IsActive()) {
		OnRuntimeDisabled();
		return;
	}
	ApplyPendingLoadingReset();
	if (globals::features::dx12Resources().IsLoading() || !globals::state || !globals::game::graphicsState ||
		!globals::state->startupMenuInitializationComplete.load(std::memory_order_acquire) ||
		(globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME))) {
		nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
		return;
	}
	if (!CanPrepareSceneInCurrentCell()) {
		if (nativeSessionStarted)
			OnRuntimeDisabled();
		return;
	}
	nativeSessionStarted = true;
	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	auto grid = globals::features::dx12Resources().GetGrid();
	if (!grid || !grid->requested.front().scope) {
		nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
		nativeSceneScope.store(0, std::memory_order_release);
		return;
	}
	const uint32_t scope = grid->requested.front().scope;
	const auto location = Util::GetPlayerSpatialLocation();
	if (!location || !location->cell->IsAttached() || (location->cell->IsExteriorCell() && !location->worldspace) ||
		scope != (location->worldspace ? location->worldspace->GetFormID() : location->cell->GetFormID())) {
		nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
		nativeSceneScope.store(0, std::memory_order_release);
		return;
	}
	nativeSceneScope.store(scope, std::memory_order_release);
	nativeReadyFrame.store(frame, std::memory_order_release);
	if (preparedNativeFrame == frame && preparedNativeScope == scope)
		return;
	preparedNativeFrame = frame;
	preparedNativeScope = scope;
	runtime->geometryCapture.Flush();
#ifdef TRACY_ENABLE
	// These are CPU inputs before deduplication and GPU publication. The
	// DX12.Geometry plots in NativePrimaryVisibility describe submitted instances.
	if (globals::features::dx12Control.GetExecutionPolicy().fullNative) {
		int64_t eligible = 0, rejected = 0, prepared = 0, pendingAlpha = 0;
		for (const auto& tile : grid->resident) {
			if (!tile)
				continue;
			eligible += tile->eligibleShapes;
			rejected += int64_t(tile->failedShapes) + tile->unlocalizedRejections;
			prepared += int64_t(tile->shapes.size());
			if (tile->alphaInputs)
				pendingAlpha += int64_t(tile->alphaInputs->size()) - int64_t(tile->alphaCursor);
		}
		TracyPlot("DX12.SceneCapture.WholeCell", int64_t(grid->wholeCell));
		TracyPlot("DX12.SceneCapture.Eligible", eligible);
		TracyPlot("DX12.SceneCapture.Rejections", rejected);
		TracyPlot("DX12.SceneCapture.Prepared", prepared);
		TracyPlot("DX12.SceneCapture.PendingAlpha", pendingAlpha);
		TracyPlot("DX12.SceneCapture.Observed", int64_t(grid->runtimeShapes.size()));
	}
#endif
	if (runtime->acceleration.Start(globals::d3d::device, globals::d3d::context, globals::features::dx12Control.GetExecutionPolicy().fullNative))
		runtime->acceleration.Request(std::move(grid));
	const bool legacy = globals::features::dx12Control.ExecutesLegacyShadows();
	if (legacy ? EnsureShadowBackend() : EnsureGeometryBackend()) {
		if (legacy)
			PrewarmShadowResources(frame, scope);
		if (!characterCasters)
			characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>(!legacy);
		characterCasters->Prepare(*backend, frame, scope,
			DX12::kCharacterUpdateInterval, DX12::kCharacterUpdateInterval);
	}
}

void DX12NativeScene::OnOpaqueRasterReady()
{
	ZoneScopedN("DX12.Engine.PublishOpaqueGeometry");
	if (!runtime)
		return;
	const bool legacy = globals::features::dx12Control.ExecutesLegacyShadows();
	if (legacy)
		DispatchNativeVisibility();
	if (IsNativeFrameReady()) {
		runtime->geometryCapture.Flush();
		if (!legacy && characterCasters && backend) {
			const auto frame = globals::game::graphicsState->GetFrameCount();
			const auto scope = nativeSceneScope.load(std::memory_order_acquire);
			characterCasters->Publish(*backend, frame, scope, DX12::kCharacterUpdateInterval, DX12::kCharacterUpdateInterval);
			publishedCharacters.store(characterCasters->Get(frame, scope), std::memory_order_release);
		}
	} else if (!legacy) {
		publishedCharacters.store({}, std::memory_order_release);
	}
	if (globals::game::graphicsState && legacy) {
		const auto frame = globals::game::graphicsState->GetFrameCount();
		BindNativeVisibility(frame);
		if (IsNativeFrameReady())
			PrewarmShadowResources(frame + 1u, nativeSceneScope.load(std::memory_order_acquire));
	}
}

void DX12NativeScene::DispatchNativeVisibility(bool finalConsumer)
{
	if (!runtime || globals::game::isVR || !globals::features::dx12Control.ExecutesLegacyShadows())
		return;
	if (!globals::game::graphicsState || !globals::state || globals::state->isMapMenuOpen ||
		(globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return;
	if (!IsNativeFrameReady())
		return;

	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	const auto viewport = Util::ConvertToDynamic(globals::state->screenSize);
	const uint32_t viewportWidth = std::isfinite(viewport.x) && viewport.x > 0.0f ? uint32_t(viewport.x) : 0u;
	const uint32_t viewportHeight = std::isfinite(viewport.y) && viewport.y > 0.0f ? uint32_t(viewport.y) : 0u;
	const auto observation = FreshWorldCameraObservation(frame);
	const bool moversChanged = finalConsumer && characterCasters &&
	                           (tracedMoverRevision != characterCasters->MoverRevision() || tracedActorRevision != characterCasters->ActorRevision() ||
								   characterCasters->HasCompletedActorWork(nativeSceneScope.load(std::memory_order_acquire)));
	if (observation && runtime->shadows->HasOffer(frame) && visibilityOfferWidth == viewportWidth && visibilityOfferHeight == viewportHeight &&
		SameOfferCamera(*observation, visibilityOfferCamera) && (!moversChanged || (boundCurrent && boundCurrent->frame == frame)))
		return;
	ZoneScopedN("DX12NativeScene::DispatchPrimaryVisibility");
	if (boundCurrent && boundCurrent->frame != frame)
		RetireNativeVisibility();
	runtime->shadows->BeginFrame(frame);
	const auto camera = observation ? std::optional{ DX12Native::BuildWorldCameraFrameBuffer(observation->entry) } : std::nullopt;
	if (camera && runtime->shadows->Matches(frame, *camera, viewportWidth, viewportHeight) && (!moversChanged || boundCurrent)) {
		return;
	}
	if (runtime->shadows->Get(frame) && !moversChanged) {
		TracyPlot("NativeLLF.visibilityCameraMismatch", int64_t(1));
	}
	if (boundCurrent)
		RetireNativeVisibility();
	runtime->shadows->Discard(frame);
	if (!viewportWidth || !viewportHeight)
		return runtime->shadows->ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::ViewportMismatch);
	if (!camera)
		return runtime->shadows->ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoCamera);
	runtime->shadows->ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::None);

	const auto nativeFrame = NativeLLF::Get().AcquireFrame(frame, finalConsumer);
	const auto built = runtime->acceleration.GetScene();
	if (!nativeFrame || !built || !built->acceleration ||
		built->scope != nativeSceneScope.load(std::memory_order_acquire) || nativeFrame->scope != built->scope)
		return runtime->shadows->ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoScene);
	if (nativeFrame->sources.empty())
		return runtime->shadows->ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoLights);

	if (!EnsureShadowBackend())
		return;

	if (!characterCasters)
		characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>();
	characterCasters->Publish(*backend, frame, built->scope,
		DX12::kCharacterUpdateInterval, DX12::kCharacterUpdateInterval);
	auto characters = characterCasters->Get(frame, built->scope);
	const bool developer = globals::state && globals::state->IsDeveloperMode();
	const uint32_t filter = developer ? shadowDiagnosticGeometry.load(std::memory_order_relaxed) : 0;
	auto controls = ShadowControls(nativeFrame->rtShadowsOverdrive);
	controls.viewportWidth = viewportWidth;
	controls.viewportHeight = viewportHeight;
	controls.captureDebugLights = WantsLightPreview();
	controls.debugPreparedCount = nativeFrame->preparedShadowCount;
	controls.diagnosticLight = shadowDiagnosticLight.load(std::memory_order_relaxed);
	controls.diagnosticGeometryMask = (filter == 0 ? 0xffu : filter) | (developer && shadowDiagnosticReceiverOnly.load(std::memory_order_relaxed) ? 0x100u : 0u);
	controls.diagnosticOverlay = WantsShadowDiagnostic();
	controls.characters = std::move(characters);
	runtime->shadows->Dispatch(*shadowBackend, *camera, built, nativeFrame, frame, controls);
	const bool offered = runtime->shadows->Matches(frame, *camera, viewportWidth, viewportHeight);
	tracedInventoryRevision = offered ? nativeFrame->revision : 0;
	tracedMoverRevision = offered ? characterCasters->MoverRevision() : 0;
	tracedActorRevision = offered ? characterCasters->ActorRevision() : 0;
	if (offered && observation) {
		visibilityOfferCamera = *observation;
		visibilityOfferWidth = viewportWidth;
		visibilityOfferHeight = viewportHeight;
	}
#ifdef TRACY_ENABLE
	if (offered && dispatchOfferFrame != frame) {
		if (const auto tick = Util::GetQpcTicks(); tick > 0) {
			dispatchOfferFrame = frame;
			dispatchOfferQpc = tick;
		}
		TracyPlot("NativeLLF.cameraDispatchFrame", int64_t(frame));
	}
#endif
}

namespace
{
	bool IsStripSystem(const RE::BSGeometry& geometry)
	{
		const auto* type = geometry.GetRTTI();
		return type && type->GetName() && std::string_view(type->GetName()) == "BSStripParticleSystem";
	}

	// IndexedTexCoord in Effect.hlsl stores (uOffset,uScale,vOffset,vScale).
	// A subtexture table alone cannot tell us the current animated frame.
	template <class Data>
	std::array<float, 4> ParticleUV(const Data& stream, uint32_t i, const std::array<float, 4>& materialUV)
	{
		if (!stream.subtextureOffsets || !stream.subTextureOffsetsCount || stream.subTextureOffsetsCount > 256u)
			return materialUV;
		// BSPSysSubTexModifier writes a per-particle selector. A missing
		// selector uses the first cell, never a guess from age or particle ID.
		uint32_t frame = 0;
		if (stream.subTextureOffsetsCount > 1u) {
			if constexpr (requires { stream.textureIndices[i]; }) {
				if (stream.textureIndices) frame = uint32_t(stream.textureIndices[i]);
			} else if constexpr (requires { stream.subTextureIndices[i]; }) {
				if (stream.subTextureIndices) frame = uint32_t(stream.subTextureIndices[i]);
			} else if constexpr (requires { stream.subtextureIndices[i]; }) {
				if (stream.subtextureIndices) frame = uint32_t(stream.subtextureIndices[i]);
			}
			if (frame >= stream.subTextureOffsetsCount) frame = 0;
		}
		const auto& offset = stream.subtextureOffsets[frame];
		if (!std::isfinite(offset.red) || !std::isfinite(offset.green) ||
			!std::isfinite(offset.blue) || !std::isfinite(offset.alpha) ||
			offset.green <= 0.f || offset.alpha <= 0.f)
			return materialUV;
		return { offset.green * materialUV[0], offset.alpha * materialUV[1],
			offset.red * materialUV[0] + materialUV[2], offset.blue * materialUV[1] + materialUV[3] };
	}
}

void DX12NativeScene::CaptureParticles(RE::BSGeometry& geometry, uint32_t frame)
{
	const auto scope = nativeSceneScope.load(std::memory_order_acquire);
	if (!scope || geometry.GetAppCulled() || !NativeMaterials::IsEffectProperty(geometry.GetGeometryRuntimeData().shaderProperty.get()))
		return;
	auto& system = static_cast<RE::NiParticleSystem&>(geometry);
	auto data = system.GetParticlesRuntimeData().particleData;
	if (!data || !data->maxNumVertices)
		return;
	auto& raw = data->GetParticlesRuntimeData();
	const bool strip = IsStripSystem(geometry);
	if (!strip && (!raw.radii || !raw.sizes || !raw.positions))
		return;
	std::scoped_lock lock(particleMutex);
	if (particleFrame.frame != frame || particleFrame.scope != scope) {
		particleFrame = {};
		particleFrame.frame = frame;
		particleFrame.scope = scope;
		capturedEmitters.clear();
	}
	const auto identity = reinterpret_cast<uintptr_t>(&geometry);
	if (particleFrame.count >= NativeRays::ParticleFrame::MaxParticles || capturedEmitters.contains(identity))
		return;
	auto count = std::min({ uint32_t(data->GetActiveVertexCount()), uint32_t(data->maxNumVertices),
		NativeRays::ParticleFrame::MaxParticles - particleFrame.count });
	if (raw.numVertices)
		count = std::min(count, uint32_t(raw.numVertices));
	if (!count)
		return;
	const auto& geometryRuntime = geometry.GetGeometryRuntimeData();
	const auto material = NativeMaterials::CaptureEffectMaterial(geometryRuntime.shaderProperty.get(), &geometry);
	const bool textureless = material.translucency != 0u && material.pbr.scales[1] > 0.5f;
	if (material.diffusePath.empty() && !textureless)
		return;
	const auto origin = system.GetParticleSystemRuntimeData().isWorldspace ? RE::NiPoint3{} :
		(geometry.GetModelData().modelBound.radius * geometry.world.scale != geometry.worldBound.radius ?
			geometry.worldBound.center : geometry.world.translate);
	NativeRays::ParticleEmitter emitter;
	if (const auto* alpha = geometryRuntime.alphaProperty.get(); alpha && alpha->GetAlphaTesting())
		emitter.alphaTest = uint32_t(alpha->alphaThreshold) | (((uint32_t(alpha->alphaFlags) >> 10u) & 7u) << 8u);
	if (const auto effectMaterial = static_cast<RE::BSEffectShaderProperty*>(geometryRuntime.shaderProperty.get())->GetMaterial();
		effectMaterial && std::isfinite(effectMaterial->softFalloffDepth) && effectMaterial->softFalloffDepth > 0.f)
		emitter.softDepth = effectMaterial->softFalloffDepth;
	if (std::isfinite(raw.aspectRatio) && raw.aspectRatio > 0.f)
		emitter.aspect = raw.aspectRatio;
	using ParticleFlag = RE::BSShaderProperty::EShaderPropertyFlag;
	emitter.distortion = !textureless && geometryRuntime.shaderProperty->flags.any(ParticleFlag::kRefraction, ParticleFlag::kTempRefraction);
	emitter.textureless = textureless;
	emitter.clampMode = material.clampMode;
	emitter.texture = material.diffusePath;
	emitter.palette = material.featurePath;
	emitter.paletteFlags = material.features;
	emitter.uvTransform = material.uvTransform;
	emitter.blendCode = material.blendCode;
	// Snapshot live trail points during the world pass, while the particle system
	// still owns the current frame's modifier state and heap allocations.
	if (strip) {
#if __has_include("RE/B/BSStripPSysData.h")
		const auto* type = data->GetRTTI();
		if (!type || !type->GetName() || std::string_view(type->GetName()) != "BSStripPSysData")
			return;
		// CommonLib declares this single NiPSysData base private. Only use the
		// typed accessor after checking both the system and payload types.
		auto& runtimeData = reinterpret_cast<RE::BSStripPSysData*>(data.get())->GetStripPSysRuntimeData();
		if (!runtimeData.stripData)
			return;
		constexpr uint32_t limit = NativeRays::ParticleFrame::MaxParticles;
		uint32_t remaining = limit - particleFrame.count;
		for (uint32_t i = 0; i < count && remaining; ++i) {
			const auto& ring = runtimeData.stripData[i];
			if (!ring.ptRingBuffer || ring.ptCapacity < 2 || ring.ptCapacity > 65536 ||
				ring.headIndex < 0 || ring.headIndex >= ring.ptCapacity ||
				ring.tailIndex < 0 || ring.tailIndex >= ring.ptCapacity ||
				ring.pointCount < 2 || ring.pointCount > uint32_t(ring.ptCapacity))
				continue;
			const uint32_t capacity = uint32_t(ring.ptCapacity);
			const uint32_t head = uint32_t(ring.headIndex), tail = uint32_t(ring.tailIndex);
			const uint32_t n = ring.pointCount;
			// Walk the live arc only. Accept an inclusive last point or the
			// next insertion slot, including a completely full wrapped ring.
			const auto fits = [=](uint32_t start, uint32_t end) {
				return (start + n - 1u) % capacity == end || (start + n) % capacity == end;
			};
			const uint32_t start = fits(tail, head) ? tail : head;
			if (!fits(start, start == tail ? head : tail))
				continue;
			const uint32_t used = std::min(n, remaining + 1u);
			NativeRays::ParticleStrip trail;
			trail.uvTransform = ParticleUV(raw, i, emitter.uvTransform);
			trail.points.reserve(used);
			// Bound traversal by the same budget as billboards, even for
			// malformed strips. Keep the newest end when capacity is tight.
			remaining -= used - 1u;
			for (uint32_t j = n - used; j < n; ++j) {
				const auto& point = ring.ptRingBuffer[(start + j) % capacity];
				const auto p = point.ptCenter + origin;
				const float radius = point.pointSize * point.pointRadius;
				if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
					!std::isfinite(radius) || radius < 0.f)
					break;
				std::array<float, 4> color{ 1.f, 1.f, 1.f, 1.f };
				if (raw.color)
					color = { point.pointColor.red, point.pointColor.green, point.pointColor.blue, point.pointColor.alpha };
				for (size_t channel = 0; channel < 3; ++channel)
					color[channel] *= material.tint[channel] * material.pbr.scales[0];
				color[3] *= float(material.translucencyAlpha) / 255.f * material.pbr.scales[3];
				if (!std::ranges::all_of(color, [](float v) { return std::isfinite(v); }))
					break;
				auto& knot = trail.points.emplace_back(NativeRays::ParticleStripPoint{
					{ p.x, p.y, p.z, radius }, color, float(j) / float(n - 1u) });
				// Engine strips can include adjacent-segment corners. Keep the
				// best opposing pair actually centered on this live point.
				float best = std::max(0.001f, radius * 0.02f);
				for (size_t u = 0; u < std::size(point.verts); ++u) {
					for (size_t v = u + 1; v < std::size(point.verts); ++v) {
						const auto a = point.verts[u] - point.ptCenter;
						const auto b = point.verts[v] - point.ptCenter;
						const auto edge = (b - a) * 0.5f;
						const float error = (a + b).Length(), width = edge.Length();
						if (error < best && width > 0.001f && width <= radius * 4.f) {
							knot.halfEdge = { edge.x, edge.y, edge.z };
							best = error;
						}
					}
				}
			}
			if (trail.points.size() == used) {
				particleFrame.count += used - 1u;
				emitter.strips.push_back(std::move(trail));
			}
		}
		if (!emitter.strips.empty()) {
			capturedEmitters.insert(identity);
			particleFrame.emitters.push_back(std::move(emitter));
		}
#endif
		return;
	}
	emitter.particles.reserve(count);
	for (uint32_t i = 0; i < count; ++i) {
		const auto p = raw.positions[i] + origin;
		const float r = raw.radii[i] * raw.sizes[i];
		if (!(r > 0.f) || !std::isfinite(r) || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
			continue;
		std::array<float, 4> color{ 1, 1, 1, 1 };
		if (raw.color)
			color = { raw.color[i].red, raw.color[i].green, raw.color[i].blue, raw.color[i].alpha };
		for (size_t j = 0; j < 3; ++j)
			color[j] *= material.tint[j] * material.pbr.scales[0];
		color[3] *= float(material.translucencyAlpha) / 255.f * material.pbr.scales[3];
		if (color[3] > 0.f && std::ranges::all_of(color, [](float v) { return std::isfinite(v); }))
			emitter.particles.push_back({ { p.x, p.y, p.z, r }, color,
				raw.rotationAngles && std::isfinite(raw.rotationAngles[i]) ? raw.rotationAngles[i] : 0.f,
				ParticleUV(raw, i, emitter.uvTransform) });
	}
	if (!emitter.particles.empty()) {
		capturedEmitters.insert(identity);
		particleFrame.count += uint32_t(emitter.particles.size());
		particleFrame.emitters.push_back(std::move(emitter));
	}
}

std::function<void()> DX12NativeScene::OnRenderPassBegin(const RE::BSRenderPass* pass)
{
	if (!globals::features::dx12Control.IsActive() || globals::game::isVR ||
		!pass || !pass->geometry ||
		!IsNativeFrameReady() ||
		!globals::state || globals::state->isMapMenuOpen ||
		(globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return nullptr;
	if (!pass->shaderProperty || pass->shaderProperty != pass->geometry->GetGeometryRuntimeData().shaderProperty.get())
		return nullptr;
	if (!DX12Native::IsLightingProperty(pass->shaderProperty, true)) {
		if (!globals::features::dx12Control.GetExecutionPolicy().fullNative || Util::IsShadowMapPass())
			return nullptr;
		const bool effect = NativeMaterials::IsEffectProperty(pass->shaderProperty);
		if (!effect && !NativeMaterials::IsWaterProperty(pass->shaderProperty))
			return nullptr;
		if (effect && (pass->geometry->GetRTTI() == globals::rtti::NiParticleSystemRTTI.get() || IsStripSystem(*pass->geometry))) {
			CaptureParticles(*pass->geometry, globals::game::graphicsState->GetFrameCount());
			return nullptr;
		}
		ObserveRigidCasterReady(*pass->geometry, globals::game::graphicsState->GetFrameCount(), nullptr);
		return nullptr;
	}
	ObserveRigidCasterReady(*pass->geometry, globals::game::graphicsState->GetFrameCount(), pass->shaderProperty);
	AuditCasterCoverage(*pass->geometry);
	return nullptr;
}

void DX12NativeScene::ObserveRigidCasterReady(RE::BSGeometry& geometry, uint32_t frame, const RE::BSShaderProperty* verifiedLightingProperty)
{
	CS_DRAW_ZONE("DX12.Engine.ObserveRigidCasterReady");
	auto* tri = geometry.AsTriShape();
	if (!tri || (geometry.AsDynamicTriShape() && !globals::features::dx12Control.GetExecutionPolicy().fullNative)) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		return;
	}
	const auto& geometryRuntime = geometry.GetGeometryRuntimeData();
	if (geometryRuntime.skinInstance || !geometryRuntime.rendererData ||
		!geometryRuntime.rendererData->rawVertexData || !geometryRuntime.rendererData->rawIndexData) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		return;
	}
	const bool fullNative = globals::features::dx12Control.GetExecutionPolicy().fullNative;
	if (fullNative && !verifiedLightingProperty) {
		const uint32_t scope = nativeSceneScope.load(std::memory_order_acquire);
		if (scope && !geometry.GetAppCulled()) {
			if (NativeMaterials::IsEffectProperty(geometryRuntime.shaderProperty.get())) {
				// An attached weapon effect is captured with its rig. Publishing it
				// as an unmasked world mover can expose a hidden third-person clone.
				bool read = false;
				auto* reference = Util::FindSceneOwner(&geometry, false, &read, NativeGeometry::kSceneOwnerDepth, true);
				const auto* player = globals::game::player;
				if (IsSkySurface(geometry, read ? reference : nullptr) ||
					(read && reference && reference->IsActor() && NativeGeometry::IsUnderRoot(&geometry, reference->Get3D(false))) ||
					(player && (NativeGeometry::IsUnderRoot(&geometry, player->Get3D(true)) ||
						NativeGeometry::IsUnderRoot(&geometry, player->Get3D(false))))) {
					if (characterCasters)
						characterCasters->ExcludeRigidMover(geometry, frame, scope);
					return;
				}
			}
			if (!characterCasters)
				characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>(true);
			const DX12Native::GeometryParticipation translucent{ true, false, DX12Native::GeometryRejection::None };
			if (!characterCasters->SkipRepeatedMoverObservation(geometry, frame, scope, translucent))
				characterCasters->ObserveRigidMover(geometry, frame, scope, true, &translucent);
		}
		return;
	}
	const auto participation = DX12Native::ClassifyGeometryWithRuntime(geometry, geometryRuntime, fullNative && bool(geometryRuntime.alphaProperty), false, frame,
		verifiedLightingProperty && geometryRuntime.shaderProperty.get() == verifiedLightingProperty, fullNative);
	if (!participation) {
		if (globals::state && globals::state->IsDeveloperMode())
			geometryRejectionCounts[size_t(participation.rejection)].fetch_add(1, std::memory_order_relaxed);
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		return;
	}
	// A prepared source at the exact live transform already has static ownership,
	// including ownerless terrain. Never submit that same source to the mover TLAS.
	if (fullNative && !geometry.AsDynamicTriShape() && CasterInTlas(geometry, true)) {
		if (globals::state && globals::state->IsDeveloperMode())
			placementObservations[size_t(NativeGeometry::Placement::Fixed)].fetch_add(1, std::memory_order_relaxed);
		if (characterCasters)
			characterCasters->ExcludeRigidMover(geometry, frame, nativeSceneScope.load(std::memory_order_acquire));
		if (participation.receiver)
			residentGeometry = &geometry;
		return;
	}
	// Full Native validates ownership before accepting a pose cache hit.
	const auto counts = tri->GetTrishapeRuntimeData();
	uint32_t firstIndex = 0, triangleCount = counts.triangleCount;
	if (fullNative && geometry.GetType() == RE::BSGeometry::Type::kMeshLODTriShape) {
		const auto& lodCounts = static_cast<const RE::BSMeshLODTriShape&>(geometry).GetMeshLODTriShapeRuntimeData().lodTriangleCounts;
		const auto slice = DX12::ResolveMeshLODSlice(geometry.GetLODMode(), lodCounts, triangleCount);
		if (!slice)
			return;
		firstIndex = slice->first;
		triangleCount = slice->second / 3u;
	}
	const auto& world = geometry.world;
	std::array<float, 13> pose{ world.scale, world.translate.x, world.translate.y, world.translate.z };
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			pose[4 + 3 * row + col] = world.rotate.entry[row][col];
	auto desc = geometryRuntime.vertexDesc;
	const uint32_t stride = desc.GetSize();
	auto heldKey = DX12Native::MakeHeldGeometryKey(reinterpret_cast<std::uintptr_t>(&geometry),
		reinterpret_cast<std::uintptr_t>(geometry.name.c_str()), pose, counts.vertexCount, triangleCount,
		uint8_t(participation.receiver) | (uint8_t(participation.caster) << 1),
		{ reinterpret_cast<uintptr_t>(geometryRuntime.rendererData->rawVertexData), reinterpret_cast<uintptr_t>(geometryRuntime.rendererData->rawIndexData + firstIndex),
			reinterpret_cast<uintptr_t>(geometry.parent), reinterpret_cast<uintptr_t>(geometryRuntime.shaderProperty.get()) },
		stride);
	const auto grid = globals::features::dx12Resources().GetGrid();
	if (!fullNative && grid && runtime->geometryCapture.Holds(heldKey, *grid))
		return;
	if (!fullNative && characterCasters && characterCasters->SkipRepeatedMoverObservation(geometry, frame,
								nativeSceneScope.load(std::memory_order_acquire), participation))
		return;
	bool ancestryRead = false;
	auto* reference = Util::FindSceneOwner(&geometry, false, &ancestryRead,
		fullNative ? NativeGeometry::kSceneOwnerDepth : 16u, fullNative);
	if (!ancestryRead)
		return;
	if (fullNative && IsSkySurface(geometry, reference)) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		if (characterCasters)
			characterCasters->ExcludeRigidMover(geometry, frame, nativeSceneScope.load(std::memory_order_acquire));
		return;
	}
	auto placement = fullNative ? NativeGeometry::ClassifyPlacement(reference) : NativeGeometry::Placement::Unknown;
	// Blended material state and transforms stay live even on fixed references.
	using ShaderFlag = RE::BSShaderProperty::EShaderPropertyFlag;
	const bool terrain = fullNative && NativeMaterials::IsTerrain(geometryRuntime.shaderProperty.get());
	if (fullNative && !terrain && (geometry.AsDynamicTriShape() ||
		geometryRuntime.shaderProperty->flags.any(ShaderFlag::kDecal, ShaderFlag::kDynamicDecal, ShaderFlag::kSoftEffect,
			ShaderFlag::kScreendoorAlphaFade, ShaderFlag::kRefraction, ShaderFlag::kTempRefraction) ||
		(geometryRuntime.alphaProperty && geometryRuntime.alphaProperty->GetAlphaBlending())))
		placement = NativeGeometry::Placement::Live;
	if (placement == NativeGeometry::Placement::Fixed) {
		constexpr uint32_t kMaxOwnerDepth = NativeGeometry::kSceneOwnerDepth;
		const auto* root = reference->Get3D(false);
		uint32_t depth = 0;
		for (RE::NiAVObject* node = &geometry; node; node = node->parent) {
			if (++depth > kMaxOwnerDepth || NativeGeometry::HasPlacementController(*node)) {
				placement = NativeGeometry::Placement::Live;
				break;
			}
			if (node == root)
				break;
		}
	}

	if (grid && grid->wholeCell && reference) {
		const auto* cell = reference->GetParentCell();
		if (cell && cell->GetFormID() != grid->requested.front().scope)
			return;
	}
	bool actorOwned = reference && reference->IsActor();
	if (fullNative && !actorOwned) {
		if (const auto* player = globals::game::player)
			actorOwned = NativeGeometry::IsUnderRoot(&geometry, player->Get3D(false)) ||
				NativeGeometry::IsUnderRoot(&geometry, player->Get3D(true));
	}
	if (fullNative && !actorOwned && placement == NativeGeometry::Placement::Unknown && grid && grid->preparedGeometry) {
		const DX12::CasterSource source{ reinterpret_cast<uintptr_t>(&geometry),
			reinterpret_cast<uintptr_t>(geometryRuntime.rendererData->rawVertexData),
			reinterpret_cast<uintptr_t>(geometryRuntime.rendererData->rawIndexData),
			counts.vertexCount, triangleCount * 3u, stride, firstIndex };
		std::array<float, 12> transform{};
		for (uint32_t row = 0; row < 3; ++row)
			for (uint32_t col = 0; col < 3; ++col)
				transform[4 * row + col] = pose[4 + 3 * row + col] * pose[0];
		transform[3] = pose[1];
		transform[7] = pose[2];
		transform[11] = pose[3];
		if (grid->preparedGeometry->HoldsNativeSource(source, transform)) {
			if (globals::state && globals::state->IsDeveloperMode())
				placementObservations[size_t(NativeGeometry::Placement::Fixed)].fetch_add(1, std::memory_order_relaxed);
			if (characterCasters)
				characterCasters->ExcludeRigidMover(geometry, frame, nativeSceneScope.load(std::memory_order_acquire));
			return;
		}
	}
	if (fullNative && globals::state && globals::state->IsDeveloperMode())
		placementObservations[size_t(actorOwned ? NativeGeometry::Placement::Actor : placement)].fetch_add(1, std::memory_order_relaxed);
	if (fullNative && actorOwned) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		if (characterCasters)
			characterCasters->ExcludeRigidMover(geometry, frame, nativeSceneScope.load(std::memory_order_acquire));
		return;
	}
	if (fullNative && reference && (reference->IsDeleted() || reference->IsDisabled())) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		return;
	}
	if (fullNative && placement == NativeGeometry::Placement::Fixed) {
		if (characterCasters)
			characterCasters->ExcludeRigidMover(geometry, frame, nativeSceneScope.load(std::memory_order_acquire));
		if (!terrain && geometryRuntime.alphaProperty && geometryRuntime.alphaProperty->GetAlphaTesting()) {
			// A prepared cutout was already accepted by CasterInTlas above.
			// Keep uncovered cutouts visible while static alpha baking is pending.
			const auto scope = nativeSceneScope.load(std::memory_order_acquire);
			if (scope) {
				if (!characterCasters)
					characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>(true);
				characterCasters->ObserveRigidMover(geometry, frame, scope, true, &participation);
			}
			return;
		}
		heldKey.owner = reinterpret_cast<uintptr_t>(reference);
		heldKey.material = reinterpret_cast<uintptr_t>(geometryRuntime.shaderProperty ? geometryRuntime.shaderProperty->material : nullptr);
		if (grid && runtime->geometryCapture.Holds(heldKey, *grid)) {
			if (participation.receiver)
				residentGeometry = &geometry;
			return;
		}
		if (grid && runtime->geometryCapture.ObservedThisFrame(heldKey, *grid, frame))
			return;
	}
	if (fullNative ? placement != NativeGeometry::Placement::Fixed : reference && (actorOwned || reference->IsDynamicForm())) {
		if (fullNative)
			runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		if (!actorOwned && globals::features::dx12Control.UsesNativeLLF() && globals::game::graphicsState) {
			if (fullNative && characterCasters && characterCasters->SkipRepeatedMoverObservation(geometry, frame,
					nativeSceneScope.load(std::memory_order_acquire), participation))
				return;
			if (fullNative && geometryRuntime.shaderProperty && geometryRuntime.shaderProperty->material) {
				if (auto* catalog = globals::features::dx12Control.GetNativeTextures())
					catalog->Observe(*geometryRuntime.shaderProperty->material, nativeSceneScope.load(std::memory_order_acquire));
			}
			const uint32_t scope = nativeSceneScope.load(std::memory_order_acquire);
			if (scope) {
				if (!characterCasters)
					characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>(globals::features::dx12Control.GetExecutionPolicy().fullNative);
				characterCasters->ObserveRigidMover(geometry, frame, scope, true, &participation, reference && placement == NativeGeometry::Placement::Live);
			}
		}
		return;
	}
	if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX))
		return;
	if (stride < 16 || stride > 256 || !counts.vertexCount || !counts.triangleCount ||
		counts.vertexCount > 65535 || counts.triangleCount > 65535)
		return;

	if (grid && !DX12::MayTakeRuntimeShape(*grid, geometry.worldBound)) {
		runtime->geometryCapture.Reject(reinterpret_cast<uintptr_t>(&geometry));
		return;
	}

	const auto* file = reference ? reference->GetFile(0) : nullptr;
	const std::string_view filename = file ? file->GetFilename() : std::string_view{};
	DX12Native::RuntimeGeometryCandidate candidate;
	candidate.referenceKey = reference && !filename.empty() ?
	                             std::format("{:06X}:{}", reference->GetLocalFormID(), filename) :
	                             std::format("render:{:016X}", reinterpret_cast<std::uintptr_t>(&geometry));
	candidate.shapeName = geometry.name.empty() ? "<unnamed>" : geometry.name.c_str();
	candidate.objectIdentity = reinterpret_cast<std::uintptr_t>(&geometry);
	candidate.parentIdentity = reinterpret_cast<uintptr_t>(geometry.parent);
	candidate.propertyIdentity = reinterpret_cast<uintptr_t>(geometryRuntime.shaderProperty.get());
	if (reference)
		candidate.source = DX12::ReadPlacement(*reference, &geometry);
	candidate.primaryReceiver = participation.receiver;
	candidate.shadowCaster = participation.caster;
	candidate.heldKey = heldKey;
	candidate.coalesceFrameObservations = fullNative;
	candidate.stride = stride;
	candidate.vertexCount = counts.vertexCount;
	candidate.triangleCount = triangleCount;
	candidate.vertices = geometryRuntime.rendererData->rawVertexData;
	candidate.indices = geometryRuntime.rendererData->rawIndexData + firstIndex;
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			candidate.transform[4 * row + col] = pose[4 + 3 * row + col] * pose[0];
	candidate.transform[3] = pose[1];
	candidate.transform[7] = pose[2];
	candidate.transform[11] = pose[3];
	if (auto* catalog = globals::features::dx12Control.GetNativeTextures()) {
		const auto* property = geometryRuntime.shaderProperty.get();
		candidate.attributes = NativeGeometry::CaptureLayout(desc);
		if (property && property->material) {
			candidate.material = NativeGeometry::CaptureMaterial(property->material, {}, property, nullptr, false, &geometry);
			if (fullNative && reference && candidate.material.acceptsProjection)
				NativeMaterials::BindProjection(candidate.material, NativeMaterials::CaptureProjection(reference->GetBaseObject()));
			catalog->Observe(*property->material, nativeSceneScope.load(std::memory_order_acquire));
		}
	}
	runtime->geometryCapture.Observe(candidate, frame, grid);
}

void DX12NativeScene::OnLoadingMenuEvent(bool opening)
{
	if (!runtime)
		return;
	if (opening)
		loadingResetPending.store(true, std::memory_order_release);
}

void DX12NativeScene::OnSceneTransitionReset(bool a_opening)
{
	if (!runtime)
		return;
	if (a_opening)
		ApplyPendingLoadingReset();
}

void DX12NativeScene::ApplyPendingLoadingReset()
{
	if (!runtime || !loadingResetPending.exchange(false, std::memory_order_acq_rel))
		return;
	ResetNativeFrameState();
	if (characterCasters)
		characterCasters->Reset();
	if (nativeSessionStarted) {
		if (runtime->shadows)
			runtime->shadows->Reset();
		runtime->acceleration.Reset();
		runtime->geometryCapture.Reset();
	}
}

void DX12NativeScene::ResetNativeFrameState()
{
	{
		std::scoped_lock lock(particleMutex);
		particleFrame = {};
		capturedEmitters.clear();
	}
	primaryVisibility.Reset();
	nativeSnowHours = -1.0f;
	nativeWeatherSnow = 0.0f;
	nativeWinterScope = 0;
	pendingWinter.reset();
	requestWinter = false;
	skyDomeCache = {};
	nativeWinter = {};
	nativeFlow.reset();
	if (globals::features::dx12Control.GetExecutionPolicy().fullNative)
		globals::features::furShells.ResetNativeMotion();
	nativeReadyFrame.store(UINT32_MAX, std::memory_order_release);
	nativeSceneScope.store(0, std::memory_order_release);
	publishedCharacters.store({}, std::memory_order_release);
	if (globals::features::dx12Control.GetExecutionPolicy().rasterLightDelivery)
		NativeLLF::GetRenderer().ResetClusterPublication();
	RetireNativeVisibility();
	preparedNativeFrame = UINT32_MAX;
	preparedNativeScope = 0;
	worldCameraObservation = visibilityOfferCamera = {};
}

void DX12NativeScene::OnRuntimeDisabled()
{
	if (!runtime)
		return;
	ResetNativeFrameState();
	characterCasters.reset();
	loadingResetPending.store(false, std::memory_order_release);
	renderOwnerThread.store(0, std::memory_order_release);
	if (!nativeSessionStarted)
		return;
	nativeSessionStarted = false;
	if (runtime->shadows)
		runtime->shadows->Reset();
	runtime->acceleration.Stop();
	runtime->geometryCapture.Reset();
}

bool DX12NativeScene::CasterInTlas(RE::BSGeometry& geometry, bool preparedReceiver) const
{
	if (!runtime)
		return false;
	const auto scene = runtime->acceleration.GetScene();
	if (!scene || !scene->inputs || scene->scope != nativeSceneScope.load(std::memory_order_acquire))
		return false;
	const auto* tri = geometry.AsTriShape();
	const auto& rt = geometry.GetGeometryRuntimeData();
	if (!tri || !rt.rendererData || rt.skinInstance || (!preparedReceiver && rt.alphaProperty) || geometry.AsDynamicTriShape())
		return false;
	const auto counts = tri->GetTrishapeRuntimeData();
	auto desc = rt.vertexDesc;
	uint32_t firstIndex = 0, indexCount = uint32_t(counts.triangleCount) * 3u;
	if (preparedReceiver && geometry.GetType() == RE::BSGeometry::Type::kMeshLODTriShape) {
		const auto& lod = static_cast<const RE::BSMeshLODTriShape&>(geometry).GetMeshLODTriShapeRuntimeData().lodTriangleCounts;
		const auto slice = DX12::ResolveMeshLODSlice(geometry.GetLODMode(), lod, counts.triangleCount);
		if (!slice)
			return false;
		firstIndex = slice->first;
		indexCount = slice->second;
	}
	const DX12::CasterSource live{ reinterpret_cast<uintptr_t>(&geometry),
		reinterpret_cast<uintptr_t>(rt.rendererData->rawVertexData), reinterpret_cast<uintptr_t>(rt.rendererData->rawIndexData),
		counts.vertexCount, indexCount, desc.GetSize(), firstIndex };
	std::array<float, 12> transform{};
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			transform[4 * row + col] = geometry.world.rotate.entry[row][col] * geometry.world.scale;
	transform[3] = geometry.world.translate.x;
	transform[7] = geometry.world.translate.y;
	transform[11] = geometry.world.translate.z;
	const auto [first, sourceEnd] = scene->inputs->casterSources.equal_range(live.geometry);
	for (auto it = first; it != sourceEnd; ++it) {
		const auto& shape = scene->inputs->geometry[it->second];
		if (preparedReceiver ? (shape->runtimeObjectKey != 0 || !shape->primaryReceiver) : !shape->shadowCaster)
			continue;
		const bool sameSource = DX12::SameCasterSource(shape->casterSource, live, shape->transform, transform, preparedReceiver);
		if (!preparedReceiver) {
			if (sameSource)
				return true;
			continue;
		}
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		const bool terrain = NativeMaterials::IsTerrain(rt.shaderProperty.get());
		const bool dynamicCoverage = !terrain && rt.shaderProperty && rt.shaderProperty->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kSoftEffect,
			Flag::kScreendoorAlphaFade, Flag::kRefraction, Flag::kTempRefraction);
		bool coverageMatches = !shape->alphaBaked && (terrain || !rt.alphaProperty ||
			(!rt.alphaProperty->GetAlphaTesting() && !rt.alphaProperty->GetAlphaBlending()));
		if (!terrain && sameSource && shape->bakedCoverage && rt.alphaProperty && !rt.alphaProperty->GetAlphaBlending() &&
			!rt.alphaProperty->GetControllers() && rt.shaderProperty && !rt.shaderProperty->GetControllers()) {
			const auto* material = rt.shaderProperty->material;
			if (material && material->GetType() == RE::BSShaderMaterial::Type::kLighting) {
				const auto current = DX12::CaptureAlphaBakeMaterial(*rt.alphaProperty,
					*static_cast<const RE::BSLightingShaderMaterialBase*>(material), desc, true, rt.shaderProperty.get());
				coverageMatches = current && *current == *shape->bakedCoverage;
			}
		}
		if (sameSource && coverageMatches && !dynamicCoverage && !NativeGeometry::HasPlacementController(geometry))
			return true;
		// Changed pose, LOD, source streams or coverage invalidate this specific
		// capture. A fresh mover/runtime observation now owns the replacement.
		globals::features::dx12Resources().RejectPrepared(shape);
	}
	return false;
}

void DX12NativeScene::AuditCasterCoverage(RE::BSGeometry& geometry) const
{
	if (!runtime)
		return;
	if (!coverageAudit.load(std::memory_order_relaxed) || !globals::state || !globals::state->IsDeveloperMode())
		return;
	(CasterInTlas(geometry) ? coveredCasterChecks : missingCasterChecks).fetch_add(1, std::memory_order_relaxed);
}

json DX12NativeScene::GetStatus() const
{
	if (!runtime)
		return { { "active", false } };
	json status = { { "active", globals::features::dx12Control.IsActive() },
		{ "clusters", runtime->shadows ? NativeLLF::GetRenderer().GetClusterStatus() : json::object() },
		{ "legacyShadowRuntime", runtime->shadows.has_value() },
		{ "nativeFrameReady", IsNativeFrameReady() },
		{ "perLightVisibility", globals::features::dx12Control.ExecutesLegacyShadows() } };
	if (globals::features::dx12Control.GetExecutionPolicy().fullNative) {
		const auto requested = radianceCache.load(std::memory_order_relaxed);
		const auto cacheInfo = primaryVisibility.GetStatus();
		const bool active = requested == NativeRays::RadianceCacheMode::NativeSpatial ?
			cacheInfo.value("spatialEntries", 0u) != 0u : cacheInfo.value("amdCacheActive", false);
		status["radianceCache"] = { { "requested", NativeRays::CacheName(requested) },
			{ "effective", NativeRays::CacheName(active ? requested : NativeRays::RadianceCacheMode::Off) },
			{ "amdImplemented", NativeRays::kAmdRadianceCacheImplemented } };
	}
	if (const auto failure = backendFailure.load(std::memory_order_acquire))
		status["backendFailure"] = *failure;
	if (const auto scheduler = DX12::PeekTaskScheduler()) {
		const auto pool = scheduler->Snapshot();
		json lanes = json::object();
		for (size_t i = 0; i < DX12::kTaskLaneCount; ++i) {
			const auto& stats = pool.lanes[i];
			lanes[DX12::kTaskLaneNames[i]] = { { "pending", stats.pending }, { "active", stats.active },
				{ "submitted", stats.submitted }, { "completed", stats.completed }, { "rejected", stats.rejected },
				{ "failed", stats.failed }, { "lastQueueUs", stats.lastQueueUs }, { "lastExecutionUs", stats.lastExecutionUs },
				{ "totalExecutionUs", stats.totalExecutionUs }, { "publications", stats.publications },
				{ "canceled", stats.canceled }, { "publicationAgeUs", stats.publicationAgeUs } };
		}
		status["taskPool"] = { { "capacity", pool.capacity }, { "active", pool.active },
			{ "peakActive", pool.peakActive }, { "accepting", pool.accepting }, { "loading", pool.loading },
			{ "shaderCompiling", pool.shaderCompiling }, { "engineCpuFraction", pool.engineCpuFraction },
			{ "captureEmaUs", pool.captureEmaUs }, { "lanes", std::move(lanes) },
			{ "engineRequests", { { "pending", pool.engineRequests.pending }, { "submitted", pool.engineRequests.submitted },
									{ "coalesced", pool.engineRequests.coalesced }, { "rejected", pool.engineRequests.rejected },
									{ "consumed", pool.engineRequests.consumed }, { "canceled", pool.engineRequests.canceled } } } };
	}
	if (const auto grid = globals::features::dx12Resources().GetGrid()) {
		json active = json::array();
		json predictive = json::object();
		for (const auto& tile : grid->resident) {
			if (!tile) {
				active.push_back(nullptr);
				continue;
			}
			json rejections = json::array();
			for (const auto& [reason, count] : tile->rejectionReasons)
				rejections.push_back({ { "reason", reason }, { "count", count } });
			active.push_back({ { "x", tile->key.x }, { "y", tile->key.y }, { "state", magic_enum::enum_name(tile->state) },
				{ "shapes", tile->shapes.size() }, { "lights", tile->lights.size() }, { "bytes", tile->bytes },
				{ "failure", tile->failureReason }, { "rejections", std::move(rejections) } });
		}
		for (const auto& tile : grid->predictiveResident) {
			const auto state = tile ? std::string(magic_enum::enum_name(tile->state)) : "Missing";
			predictive[state] = predictive.value(state, 0) + 1;
		}
		status["grid"] = { { "scope", grid->requested.front().scope }, { "size", grid->size },
			{ "revision", grid->geometryRevision }, { "runtimeShapes", grid->runtimeShapes.size() },
			{ "activeTiles", std::move(active) }, { "predictiveStates", std::move(predictive) } };
	}
	if (const auto scene = runtime->acceleration.GetScene(); scene && scene->acceleration && scene->inputs) {
		status["tlas"] = { { "published", true }, { "scope", scene->scope }, { "revision", scene->geometryRevision },
			{ "instances", scene->inputs->geometry.size() }, { "preparedShapes", scene->inputs->preparedShapes },
			{ "observedShapes", scene->inputs->observedShapes }, { "duplicateShapes", scene->inputs->duplicateShapes },
			{ "triangles", scene->inputs->triangles }, { "blasBytes", scene->blasBytes }, { "tlasBytes", scene->tlasBytes }, { "uniqueBlas", scene->bottoms.size() } };
		if (const auto& geometry = scene->renderGeometry)
			status["nativeGeometry"] = { { "published", true }, { "surfaces", geometry->surfaces },
				{ "supportedSurfaces", geometry->supportedSurfaces }, { "attributeSurfaces", geometry->attributeSurfaces }, { "diffusePaths", geometry->diffusePaths.size() }, { "alphaBakedSurfaces", geometry->alphaSurfaces },
				{ "uniqueGeometryBuffers", geometry->buffers.size() }, { "geometryAllocationBytes", geometry->geometryBytes },
				{ "surfaceTableAllocationBytes", geometry->tableBytes }, { "attributeAllocationBytes", geometry->attributeBytes } };
		else if (globals::features::dx12Control.GetExecutionPolicy().fullNative)
			status["nativeGeometry"] = { { "published", false } };
	} else {
		status["tlas"] = { { "published", false } };
	}
	if (const auto characters = GetPublishedCharacters(); characters && globals::features::dx12Control.GetExecutionPolicy().fullNative) {
		uint64_t parts = 0, bytes = 0;
		for (const auto& surface : characters->surfaces)
			if (surface.partRecords) {
				parts += surface.partRecords->size();
				for (const auto& part : *surface.partRecords)
					bytes += part.Bytes();
			}
		status["nativeCharacterGeometry"] = { { "frame", characters->frame }, { "instances", characters->surfaces.size() },
			{ "mappedParts", parts }, { "metadataBytes", bytes }, { "attributeSpace", "posed_world_or_rigid_local" } };
	}
	if (globals::features::dx12Control.GetExecutionPolicy().fullNative) {
		namespace stats = DX12Native::Stats;
		status["primaryVisibility"] = primaryVisibility.GetStatus();
		status["nativeTimingMs"] = { { "preFGInterval", stats::frameMs.load() }, { "preShadowMaps", stats::captureMs.load() },
			{ "opaque", stats::opaqueMs.load() }, { "cameraPublication", stats::publishMs.load() }, { "preUpscale", stats::preUpscaleMs.load() },
			{ "staticGpuBatch", stats::staticBuildMs.load() }, { "actorGpuBatch", stats::actorBuildMs.load() }, { "moverGpuBatch", stats::moverBuildMs.load() } };
		status["nativeMemoryBytes"] = { { "private", stats::privateBytes.load() }, { "workingSet", stats::workingSet.load() },
			{ "peakPrivateSample", stats::peakPrivate.load() }, { "peakWorkingSet", stats::peakWorkingSet.load() },
			{ "local", stats::localUsage.load() }, { "peakLocalSample", stats::peakLocal.load() },
			{ "localBudget", stats::localBudget.load() }, { "effectiveAvailable", stats::availableBytes.load() } };
		status["placementObservations"] = {
			{ "unknown", placementObservations[0].load(std::memory_order_relaxed) },
			{ "actor", placementObservations[1].load(std::memory_order_relaxed) },
			{ "potentialStatic", placementObservations[2].load(std::memory_order_relaxed) },
			{ "potentialMover", placementObservations[3].load(std::memory_order_relaxed) } };
	}
	status["casterCoverage"] = { { "coveredCasterChecks", coveredCasterChecks.load(std::memory_order_relaxed) },
		{ "missingCasterChecks", missingCasterChecks.load(std::memory_order_relaxed) } };
	if (runtime->shadows) {
		status["trace"] = { { "lastOutcome", magic_enum::enum_name(runtime->shadows->LastOutcome()) }, { "lights", runtime->shadows->LastLightCount() },
			{ "producedVisibilitySlices", runtime->shadows->LastLightCount() },
			{ "preset", "Raw" } };
		if (globals::game::graphicsState) {
			if (const auto mask = runtime->shadows->Get(globals::game::graphicsState->GetFrameCount())) {
				status["trace"]["secondaryWidth"] = mask->width;
				status["trace"]["secondaryHeight"] = mask->height;
			}
		}
	} else {
		status["trace"] = { { "lastOutcome", "Disabled" }, { "lights", 0 }, { "producedVisibilitySlices", 0 } };
	}
	if (characterCasters) {
		const auto frame = globals::game::graphicsState ? globals::game::graphicsState->GetFrameCount() : UINT32_MAX;
		const auto casters = characterCasters->Get(frame, nativeSceneScope.load(std::memory_order_acquire));
		status["characterCasters"] = { { "submitted", bool(casters) }, { "parts", casters ? casters->parts : 0u },
			{ "triangles", casters ? casters->triangles : 0u }, { "rigidInstances", casters ? casters->rigidInstances : 0u },
			{ "updateInterval", 1u },
			{ "npcPoseAge", characterCasters->PoseAge(0, frame, nativeSceneScope.load(std::memory_order_acquire)) },
			{ "playerPoseAge", characterCasters->PoseAge(1, frame, nativeSceneScope.load(std::memory_order_acquire)) },
			{ "rejectedParts", characterCasters->RejectedParts() }, { "failure", characterCasters->Failure() } };
	}
	if (globals::features::dx12Control.UsesNativeLLF()) {
		if (const auto inventory = NativeLLF::Get().GetLatest()) {
			auto lightStatus = NativeLLF::InventoryStatus(*inventory);
			lightStatus["published"] = inventory->sources.size();
			lightStatus["shadowEligible"] = inventory->shadowLights.size();
			const auto policy = DX12Native::ExecutionPolicy(inventory->rtShadowsOverdrive);
			lightStatus["overdrive"] = inventory->rtShadowsOverdrive;
			lightStatus["staticReach"] = policy.reach;
			lightStatus["dynamicReach"] = policy.reach;
			lightStatus["proximityPercent"] = policy.proximityScale * 100.0f;
			lightStatus["authoredShadow"] = inventory->authoredShadowCount;
			lightStatus["inheritedShadow"] = inventory->inheritedShadowCount;
			lightStatus["countPromotedShadow"] = inventory->promotedShadowCount;
			lightStatus["overflow"] = inventory->overflowCount;
			lightStatus["invalidShadowProjection"] = inventory->invalidShadowProjectionCount;
			status["nativeLLF"] = std::move(lightStatus);
		}
	}
	return status;
}

void DX12NativeScene::RetireNativeVisibility()
{
	if (!boundCurrent || !backend)
		return;
	ID3D11ShaderResourceView* empty = nullptr;
	backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &empty);
	const auto value = nativeVisibilityConsumed.Next();
	const auto hr = backend->d3d11Context->Signal(nativeVisibilityConsumed.fence11.get(), value);
	auto held = std::move(boundCurrent);
	DX12Native::RetireAfterFences(std::move(held), backend->d3d12Device,
		{ DX12Native::FencePoint(nativeVisibilityConsumed.fence12.get(), SUCCEEDED(hr) ? value : UINT64_MAX) });
	tracedInventoryRevision = 0;
	tracedMoverRevision = tracedActorRevision = 0;
}

void DX12NativeScene::BindNativeVisibility(uint32_t frame, bool worldConsumer)
{
	if (!runtime || !globals::features::dx12Control.ExecutesLegacyShadows())
		return;
	using namespace DX12Native;
	if (boundCurrent && boundCurrent->frame != frame)
		RetireNativeVisibility();
	if (worldConsumer)
		RecordPublishedWorldCamera();
	DispatchNativeVisibility(worldConsumer);
#ifdef TRACY_ENABLE
	if (worldConsumer && consumerTimingFrame != frame) {
		consumerTimingFrame = frame;
		if (dispatchOfferFrame == frame) {
			const auto now = Util::GetQpcTicks();
			const auto frequency = Util::GetQpcFrequency();
			if (now > 0 && frequency > 0)
				TracyPlot("NativeLLF.dispatchOfferLeadMs", Util::QpcElapsedUs(dispatchOfferQpc, now, frequency) / 1000.0);
		}
	}
#endif
	runtime->shadows->FinishPending(true);
	if (!backend)
		return;
	const auto traced = runtime->shadows->Get(frame);
	const auto inventory = NativeLLF::Get().Get(frame);
	if (!inventory || inventory->revision != tracedInventoryRevision || !traced ||
		!traced->lightVisibility || !traced->lightVisibilityFence || !traced->lightVisibilityValue) {
		RetireNativeVisibility();
		return;
	}
	if (boundCurrent != traced) {
		try {
			if (!nativeVisibilityConsumed.fence11)
				nativeVisibilityConsumed.Create(backend->d3d12Device.get(), backend->d3d11Device.get(), "NativeLLF::VisibilityConsumed");
			const uint64_t completed = traced->lightVisibilityFence->GetCompletedValue();
			TracyPlot("NativeLLF.visibilityQueueWait", int64_t(completed < traced->lightVisibilityValue));
			if (completed == UINT64_MAX || (completed < traced->lightVisibilityValue &&
											   FAILED(backend->d3d11Context->Wait(traced->lightVisibilityFence.get(), traced->lightVisibilityValue))))
				return;
		} catch (...) {
			return;
		}
		boundCurrent = traced;
	}
	ID3D11ShaderResourceView* visibility = boundCurrent->lightVisibility->srv;
	backend->d3d11Context->PSSetShaderResources(NATIVE_LIGHT_VISIBILITY_SLOT, 1, &visibility);
}

uint32_t DX12NativeScene::NativeShadowSlot(uint32_t frame, uint32_t index, const NativeLLF::Frame* pinned) const
{
	if (!globals::features::dx12Control.ExecutesLegacyShadows() || !boundCurrent || boundCurrent->frame != frame)
		return DX12Native::kNoLightShadow;
	const auto owner = pinned ? std::shared_ptr<const NativeLLF::Frame>{} : NativeLLF::Get().Get(frame);
	const auto* inventory = pinned ? pinned : owner.get();
	if (!inventory || inventory->revision != tracedInventoryRevision || index >= inventory->raster.size())
		return DX12Native::kNoLightShadow;
	const uint32_t slot = inventory->raster[index].nativeShadow;
	return slot < boundCurrent->visibilityLightCount ? slot : DX12Native::kNoLightShadow;
}

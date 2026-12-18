#pragma once

#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12NativeRuntimeCapture.h"
#include "DX12NativeShadowTrace.h"
#include "Feature.h"
#include "NativeLightPublication.h"
#include "NativeCamera.h"
#include "NativePrimaryVisibility.h"
#include "../NativeRays/SamplingPolicy.h"
#include "../NativeRays/RadianceCachePolicy.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include "../NativeRays/LightingInputs.h"
#include "../NativeRays/SkyDome.h"
#include <vector>


// Native primary DXR receiver and per-light surface visibility.
struct DX12NativeScene final
{
	void DrawSettings();
	void DrawEyeAdaptationSettings();
	bool EyeAdaptationEnabled() const { return eyeAdaptation.load(std::memory_order_relaxed); }
	void DrawMaterialSettings();
	void DrawRaySettings();
	void DrawRadianceCacheSettings();
	void DrawNativeStatistics() const;
	uint32_t RequestedPipelineOptions() const;
	void DrawDevSettings();
	bool RTShadowsOverdrive() const { return rtShadowsOverdrive.load(std::memory_order_relaxed); }
	DX12Native::NativeLightSettings NativeLLFSpatialSettings() const { return { runtimeUnificationRadius.load(), preparedExclusionRadius.load() }; }
	uint32_t NativeLLFObservationInterval() const;
	json GetStatus() const;
	bool CasterInTlas(RE::BSGeometry& geometry, bool preparedReceiver = false) const;
	void AuditCasterCoverage(RE::BSGeometry& geometry) const;
	std::shared_ptr<const DX12Native::TopLevel> GetPublishedScene() const { return runtime ? runtime->acceleration.GetScene() : nullptr; }
	std::shared_ptr<const DX12Native::CharacterCasterFrame> GetPublishedCharacters() const { return publishedCharacters.load(std::memory_order_acquire); }
	// Native scene work follows boot-latched NativeLLF ownership.
	bool AllowsNativeSceneWork() const;
	void DrawOverlay();
	bool IsOverlayVisible() const;
	inline static thread_local const RE::BSGeometry* residentGeometry = nullptr;
	std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* pass);
	void PreShadowMaps();
	void PumpNativeTextures();
	// Prepares a loading destination through the same acceleration worker without scene ownership.
	void PrepareLoadingScene(std::shared_ptr<const DX12::Grid> grid);
	// Retires a whole-cell build when it cannot fit the current DXGI budget.
	bool IsWholeCellBudgetDeferred(uint64_t revision) const { return runtime && runtime->acceleration.WholeCellBudgetDeferred(revision); }
	bool RetireBudgetDeferredWholeCell(uint64_t revision)
	{
		if (!IsWholeCellBudgetDeferred(revision))
			return false;
		runtime->acceleration.Reset();
		runtime->geometryCapture.Reset();
		nativeSceneScope.store(0, std::memory_order_release);
		return true;
	}
	void RejectRuntimeGeometry(uintptr_t object)
	{
		if (runtime)
			runtime->geometryCapture.Reject(object);
	}
	void LoadSettings(json& a_input, bool legacyShadows);
	static void SaveSettings(json& output, const DX12NativeScene* instance);
	void OnOpaqueRasterReady();
	void PostPostLoad();
	void OnFrameJitterReady();
	void OnWorldCameraBuilt(const DX12Native::CameraStateEntry& entry, bool jittered);
	void OnWorldCameraPublished();
	void OfferPrimaryDiagnostic(const std::shared_ptr<const DX12Native::NativeCameraSnapshot>& camera, DXGI_FORMAT format, bool required = false);
	void PublishPrimaryDiagnostic(const DX12Native::NativeCameraSnapshot& camera, NativeComposite::Composite& composite);
	uint32_t EffectivePrimaryMode() const;
	bool WantsPrimaryDiagnostic() const;
	void ResetPrimaryDiagnostic() { primaryVisibility.Reset(); }
	// Frame-wide policy established before SCM scheduling.
	bool IsNativeFrameReady() const;
	void OnLoadingMenuEvent(bool opening);
	void OnSceneTransitionReset(bool a_opening);
	void OnRuntimeDisabled();
	// Submit once the world camera and ordered light inventory are available.
	void DispatchNativeVisibility(bool finalConsumer = false);
	void BindNativeVisibility(uint32_t frame, bool worldConsumer = false);
	uint32_t NativeShadowSlot(uint32_t frame, uint32_t index, const NativeLLF::Frame* pinned = nullptr) const;

private:
	// Gates native scene work; never disables DX11 baseline shadows.
	bool CanPrepareSceneInCurrentCell() const;
	bool nativeSessionStarted = false;  // Render/main-thread lifecycle.
	std::atomic<bool> loadingResetPending{ false };
	void ApplyPendingLoadingReset();
	void ResetNativeFrameState();
	std::optional<GraphicsBackend> backend, shadowBackend;
	DX12Native::PrimaryVisibility primaryVisibility;
	float nativeSnowHours = -1.0f, nativeWeatherSnow = 0.0f;
	uint32_t nativeWinterScope = 0;
	NativeRays::SkyDomeCache skyDomeCache;
	struct WinterRequest
	{
		NativeRays::WinterInputs result;
		std::atomic<bool> ready{ false };
	};
	std::shared_ptr<WinterRequest> pendingWinter;
	bool requestWinter = false;
	NativeRays::WinterInputs nativeWinter;
	std::shared_ptr<const NativeRays::WaterFlowGrid> nativeFlow;
	std::mutex particleMutex;
	NativeRays::ParticleFrame particleFrame;
	std::unordered_set<uintptr_t> capturedEmitters;
	void CaptureParticles(RE::BSGeometry& geometry, uint32_t frame);
	uint32_t primaryDiagnosticMode = 0;
	bool EnsureGeometryBackend();
	bool EnsureShadowBackend();
	bool CanPrepareNativeFrame() const;
	void PrepareNativeFrame();
	void ObserveRigidCasterReady(RE::BSGeometry& geometry, uint32_t frame, const RE::BSShaderProperty* verifiedProperty);
	void PrewarmShadowResources(uint32_t frame, uint32_t scope);
	DX12Native::ShadowTraceControls ShadowControls(bool overdrive) const;
	std::atomic<uint32_t> renderOwnerThread{ 0 };
	uint32_t preparedNativeFrame = UINT32_MAX, preparedNativeScope = 0;
	uint64_t tracedMoverRevision = 0, tracedActorRevision = 0;
	bool preparingNativeFrame = false;
	uint32_t dispatchOfferFrame = UINT32_MAX, consumerTimingFrame = UINT32_MAX;
	int64_t dispatchOfferQpc = 0;
	struct Runtime
	{
		DX12Native::RuntimeGeometryCapture geometryCapture;
		DX12Native::AccelerationWorker acceleration;
		std::optional<DX12Native::ShadowMaskTrace> shadows;
	};
	std::optional<Runtime> runtime;
	std::unique_ptr<DX12Native::NativeCharacterCasters> characterCasters;
	std::atomic<std::shared_ptr<const DX12Native::CharacterCasterFrame>> publishedCharacters;
	SharedFence nativeVisibilityConsumed;
	std::shared_ptr<const DX12Native::ShadowMaskFrame> boundCurrent;
	uint64_t tracedInventoryRevision = 0;
	void RetireNativeVisibility();
	struct SettingsDefaults
	{
		static constexpr bool staticLightGuides = true, overdrive = false, softShadows = true, debugRTLights = false;
		static constexpr float shadowSoftness = 0.65f;
		static constexpr uint32_t runtimeRadius = DX12Native::kDefaultRuntimeUnificationRadius;
		static constexpr uint32_t preparedRadius = DX12Native::kDefaultPreparedExclusionRadius;
	};
	std::atomic<bool> staticLightGuides{ SettingsDefaults::staticLightGuides };
	std::atomic<bool> rtShadowsOverdrive{ SettingsDefaults::overdrive };
	std::atomic<bool> softShadows{ SettingsDefaults::softShadows };
	std::atomic<bool> nativeReconstruction{ true }, experimentalRR{ false }, overlapStatic{ true };
	std::array<std::atomic<float>, 3> shadowPolicy{ 0.01f, 0.5f, 1.f };
	std::array<std::atomic<float>, 12> transportTuning{ 0.2f, 4.f, 0.002f, 1.f, 0.45f, 0.5f, 0.1f, 0.5f, 0.35f, 0.2f, 64.f, 1.f };
	std::array<std::atomic<float>, 4> skyTuning{ 1.f, 1.f, 0.6f, 1.f };
	std::atomic<bool> eyeAdaptation{ false };
	std::array<std::atomic<float>, 6> exposureTuning{ 0.f, 0.125f, 8.f, 1.5f, 3.f, 0.05f };
	std::array<std::atomic<float>, 4> rayTuning{ 8192.f, 0.025f, 0.05f, 8.f };
	std::array<std::atomic<float>, 6> cacheTuning{ 16.f, 7.f, 8.f, 32.f, 16.f, 32768.f };
	std::atomic<uint32_t> cacheLogSize{ 16 }, cacheReset{ 0 }, amdCacheMode{ 0 };
	std::atomic<bool> measureCache{ false }, cacheOverlay{ false };
	std::atomic<NativeRays::RadianceCacheMode> radianceCache{ NativeRays::RadianceCacheMode::NativeSpatial };
	std::array<std::atomic<bool>, 4> nativeCheckerboard{}, nativeQuarter{};
	std::atomic<bool> snowOverride{ false };
	std::array<std::atomic<float>, 8> snowValues{ 0.3f, 0.9f, 0.45f, 0.9f, 0.5f, 0.02f, 0.02f, 1.0f };
	std::array<std::atomic<int>, 4> nativeSamples{ NativeRays::SamplingPolicy::defaults[0], NativeRays::SamplingPolicy::defaults[1],
		NativeRays::SamplingPolicy::defaults[2], NativeRays::SamplingPolicy::defaults[3] };
	std::atomic<float> shadowSoftness{ SettingsDefaults::shadowSoftness };
	// One immutable, ordered light selection shared by SCM and the RayQuery dispatch.
	std::atomic<uint32_t> nativeSceneScope{ 0 };
	std::atomic<uint32_t> nativeReadyFrame{ UINT32_MAX };
	std::atomic<bool> debugRTLights{ SettingsDefaults::debugRTLights };
	bool WantsLightPreview() const;
	bool WantsShadowDiagnostic() const;
	void DrawShadowDiagnostic();
	std::atomic<uint32_t> shadowDiagnosticMode{ 0 }, shadowDiagnosticLight{ 0 }, shadowDiagnosticGeometry{ 0 };
	std::atomic<bool> shadowDiagnosticReceiverOnly{ false };
	std::array<std::atomic<uint64_t>, 8> geometryRejectionCounts{};
	// Diagnostic counts on the existing uncached owner walk, not admission policy.
	std::array<std::atomic<uint64_t>, 4> placementObservations{};
	std::atomic<uint32_t> runtimeUnificationRadius{ SettingsDefaults::runtimeRadius };
	std::atomic<uint32_t> preparedExclusionRadius{ SettingsDefaults::preparedRadius };
	std::atomic<bool> coverageAudit{ false };
	mutable std::atomic<uint64_t> coveredCasterChecks{ 0 }, missingCasterChecks{ 0 };
};

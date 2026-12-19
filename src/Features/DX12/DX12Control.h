#pragma once

#include "DX12ControlMode.h"
#include "../OverlayFeature.h"
#include "AdaptiveWorkloadBudget.h"

#include <atomic>
#include <memory>

struct DX12Resources;
struct DX12NativeScene;
namespace NativeComposite
{
	class Composite;
}
namespace DX12Native
{
	class NativeCamera;
	struct CameraStateEntry;
}
namespace NativeTextures
{
	class Catalog;
}
namespace NativeLLF
{
	class LightingFeature;
}

// Session-wide native DX12 opt-in.
struct DX12Control final : OverlayFeature
{
	DX12Control();
	~DX12Control();
	DX12Resources& Resources();
	DX12NativeScene& Scene();
	struct Settings
	{
		DX12::AdaptiveBudgetSettings Budget;
	};

	std::string GetName() override { return "DX12"; }
	std::string GetShortName() override { return "DX12"; }
	std::string_view GetCategory() const override { return FeatureCategories::kDX12; }
	bool AllowsPresetBootPreference() const override { return false; }
	bool HasCustomBootUI() const override { return true; }
	bool HasAnyPendingRestart() const override;
	/** @brief Persisted renderer preference, independent of the DX12 master gate. */
	DX12Native::RendererMode GetPreferredMode() const { return modeSettings.mode; }
	/** @brief Update the next-boot preference without changing the running renderer. */
	void SetPreferredMode(DX12Native::RendererMode mode) { modeSettings.mode = mode; }
	/** @brief Effective next-boot renderer, including the master gate. */
	DX12Native::RendererMode GetSelectedMode() const;
	/** @brief Renderer ownership latched for the current session. */
	DX12Native::RendererMode GetActiveMode() const;
	DX12Native::RendererExecutionPolicy GetExecutionPolicy() const { return DX12Native::RendererPolicy(GetActiveMode()); }
	bool ExecutesLegacyShadows() const { return IsActive() && GetExecutionPolicy().legacyShadows; }
	/** @brief Baseline features excluded from this session before their initialization. */
	bool SuppressesFeature(std::string_view feature) const;
	std::span<const FeatureReplacement> GetFeatureReplacements() const override;
	bool ReplacesFeature(std::string_view feature, ReplacementState state) const override;
	const char* GetSettingsLockReason(std::string_view feature) const override;
	bool HasActiveFeatureReplacements() const override { return UsesNativeLLF(); }
	bool HasRequestedFeatureReplacements() const override;
	bool SupportsVR() override { return false; }
	std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
	std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;
	bool HasShaderDefine(RE::BSShader::Type type) override { using enum RE::BSShader::Type; return GetExecutionPolicy().rasterLightDelivery && (type == Lighting || type == Grass || type == Particle || type == Effect || type == Water); }
	// Whether native work may be submitted this frame.
	bool IsActive() const { return loaded && session.load(std::memory_order_acquire) == SessionState::Active; }
	// Light producer ownership is latched at boot, including after a DX12 device failure.
	bool UsesNativeLLF() const { return session.load(std::memory_order_acquire) != SessionState::Inactive; }
	void DrawSettings() override;
	void DrawUnloadedUI() override;
	void LoadSettings(json& input) override;
	void SaveSettings(json& output) override;
	void RestoreDefaultSettings() override;
	void OnRuntimeDisabled() override;
	void RegisterUxActions() override;
	void PostPostLoad() override;
	void DataLoaded() override;
	void SetupResources() override;
	void PreCreateRenderTargets() override;
	void GameReset() override;
	/** @brief Returns the Full Native compositor only while the boot session is active. */
	NativeComposite::Composite* GetComposite() const;
	DX12Native::NativeCamera* GetNativeCamera() const;
	NativeTextures::Catalog* GetNativeTextures() const;
	void ObserveNativeCamera(const DX12Native::CameraStateEntry& entry);
	void PublishNativeCamera(bool required = false);
	/** @brief Invokes the shared pre-upscaling boundary. */
	void BindNativeWorldContext(uint32_t frame);
	void OnPreUpscale();
	/** @brief Stops the compositor before renderer shutdown. */
	void ShutdownComposite();
	void Prepass() override;
	void Reset() override;
	bool WantsPreShadowMapsHook() const override { return UsesNativeLLF(); }
	void PreShadowMaps() override;
	bool WantsRenderPassHook() const override { return IsActive(); }
	std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* pass) override;
	bool WantsRenderPassSkipHook() const override { return UsesNativeLLF(); }
	/** @brief Skips a shadow-map draw whose geometry or shader property was freed after the pass was queued. */
	bool ShouldSkipRenderPass(const RE::BSRenderPass* pass) override;
	bool WantsOpaqueRasterReadyHook() const override { return IsActive(); }
	void OnOpaqueRasterReady() override;
	bool WantsPreShadowMapsCompleteHook() const override { return UsesNativeLLF(); }
	void OnPreShadowMapsComplete() override;
	bool WantsWorldCameraHooks() const override { return UsesNativeLLF(); }
	void OnWorldCameraBuilt(RE::BSGraphics::CameraStateData& a_entry, bool a_jitter) override;
	void OnWorldCameraPublished() override;
	bool WantsFrameJitterReadyHook() const override { return UsesNativeLLF(); }
	void OnFrameJitterReady() override;
	bool WantsLoadingMenuEvent() const override { return IsActive(); }
	void OnLoadingMenuEvent(bool opening) override;
	void OnSceneTransitionReset(bool opening) override;
	void DrawOverlay() override;
	bool IsOverlayVisible() const override;

private:
	enum class SessionState : uint8_t
	{
		Inactive,
		Active,
		Stopped
	};
	std::atomic<SessionState> session{ SessionState::Inactive };
	LUID probedAdapter{};
	NativeLLF::LightingFeature& Lighting();
	void DrawModeSelector();
	void DrawSimpleSettings();
	DX12Native::RendererModeSettings modeSettings;
	Util::Settings::BootSnapshot<DX12Native::RendererModeSettings> modeBootSnapshot{ DX12Native::kRendererRestartFields };
	Settings settings;
	struct Services;
	std::unique_ptr<Services> services;
};

#include "DX12Control.h"
#include "../../../package/Shaders/Common/NativePrimaryVisibilityABI.hlsli"
#include "../NativeComposite/NativeComposite.h"
#include "../LightLimitFix/ShadowCasterManager.h"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeTextures/NativeTextures.h"
#include "../Skin.h"
#include "../SubsurfaceScattering.h"
#include "../WetnessEffects.h"
#include "../Upscaling.h"
#include "../NativeLLF/NativeLightingFeature.h"
#include "DX12NativeScene.h"
#include "NativeCamera.h"
#include "DX12Resources.h"
#include "NativeStats.h"
#include "ShaderCache.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "GraphicsBackend.h"
#include "IlluminationMaterials.h"
#include "State.h"
#include "Utils/ActiveClusteredLighting.h"
#include "Utils/DevBenchUx.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#include <array>
#include <atomic>
#include <cassert>
#include <d3d12.h>
#include <dxgi1_2.h>

namespace
{
	LUID ProbeEngineAdapter(const DX12Native::RendererExecutionPolicy& policy)
	{
		winrt::com_ptr<IDXGIFactory1> factory;
		DX::ThrowIfFailed(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())));
		winrt::com_ptr<IDXGIAdapter1> adapter;
		DX::ThrowIfFailed(factory->EnumAdapters1(0, adapter.put()));
		DXGI_ADAPTER_DESC1 desc{};
		DX::ThrowIfFailed(adapter->GetDesc1(&desc));
		winrt::com_ptr<ID3D12Device> device;
		DX::ThrowIfFailed(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put())));
		D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
		DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)));
		if (options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
			throw std::runtime_error("the game's adapter has no DXR tier 1.1");
		const auto requireShader = [](const char* name) {
			std::error_code ec;
			if (!std::filesystem::is_regular_file(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / name, ec))
				throw std::runtime_error(std::format("missing native shader {}", name));
		};
		for (const auto* name : { "BuildLightClusters.dxil", "BuildStaticLightGuide.dxil", "CharacterSkinning.dxil", "ShadowRTRawSlices.dxil", "ShadowRTSoftSlices.dxil" })
			requireShader(name);
		if (policy.raytracedIllumination) {
			requireShader("RaytracedIllumination.dxil");
			requireShader("PrepareIllumination.hlsl");
			requireShader("DeformIllumination.hlsl");
		}
		GraphicsBackend::AdoptSharedDevice(std::move(device));
		return desc.AdapterLuid;
	}
}

struct DX12Control::Services
{
	NativeLLF::LightingFeature lighting;
	DX12Resources resources;
	DX12NativeScene scene;
	std::unique_ptr<NativeComposite::Composite> composite;
	std::unique_ptr<DX12Native::NativeCamera> camera;
	std::unique_ptr<NativeTextures::Catalog> textures;
};

DX12Control::DX12Control() = default;
DX12Control::~DX12Control() = default;

DX12Resources& DX12Control::Resources()
{
	assert(services);
	return services->resources;
}

DX12NativeScene& DX12Control::Scene()
{
	assert(services);
	return services->scene;
}

NativeLLF::LightingFeature& DX12Control::Lighting()
{
	assert(services);
	return services->lighting;
}

namespace globals::features
{
	DX12Resources& dx12Resources() { return dx12Control.Resources(); }
	DX12NativeScene& dx12NativeScene() { return dx12Control.Scene(); }
}

DX12Native::RendererMode DX12Control::GetSelectedMode() const
{
	return DX12Native::ResolveRendererMode(globals::state && !globals::state->IsFeatureDisabled("DX12"), GetPreferredMode());
}

DX12Native::RendererMode DX12Control::GetActiveMode() const
{
	if (!UsesNativeLLF())
		return DX12Native::RendererMode::Off;
	return modeBootSnapshot.Boot(&DX12Native::RendererModeSettings::mode);
}

bool DX12Control::HasAnyPendingRestart() const
{
	return globals::state && GetSelectedMode() != GetActiveMode();
}

bool DX12Control::SuppressesFeature(std::string_view feature) const
{
	return DX12Native::SuppressesBaselineFeature(GetActiveMode(), feature) || (feature == "LightLimitFix" && UsesNativeLLF());
}

const char* DX12Control::GetSettingsLockReason(std::string_view feature) const
{
	if (DX12Native::SuppressesBaselineFeature(GetActiveMode(), feature)) {
		if (GetExecutionPolicy().raytracedIllumination)
			return T("menu.dx12.master.illumination_replaced", "Raytraced Illumination replaces this feature for the current session.");
		return T("menu.dx12.master.baseline_suppressed", "Full Native disables this baseline feature for the current session.");
	}
	return Feature::GetSettingsLockReason(feature);
}

std::span<const Feature::FeatureReplacement> DX12Control::GetFeatureReplacements() const
{
	static const std::array replacements{
		FeatureReplacement{ "LightLimitFix", []() -> const char* { return T("menu.dx12.master.llf_replaced", "NativeLLF replaces Light Limit Fix for this session."); } }
	};
	return replacements;
}

bool DX12Control::HasRequestedFeatureReplacements() const
{
	return !globals::game::isVR && GetSelectedMode() != DX12Native::RendererMode::Off;
}

bool DX12Control::ReplacesFeature(std::string_view feature, ReplacementState state) const
{
	if (globals::game::isVR)
		return false;
	if (state == ReplacementState::Effective)
		return SuppressesFeature(feature);
	const auto mode = GetSelectedMode();
	return DX12Native::SuppressesBaselineFeature(mode, feature) ||
		(mode != DX12Native::RendererMode::Off && feature == "LightLimitFix");
}

void DX12Control::DrawUnloadedUI()
{
	DrawModeSelector();
	if (!failedLoadedMessage.empty())
		Feature::DrawUnloadedUI();
}

void DX12Control::DrawModeSelector()
{
	using DX12Native::RendererMode;
	const char* modes[] = {
		T("menu.dx12.master.mode_off", "Off"),
		T("menu.dx12.master.mode_rt_shadows", "RT Shadows"),
		T("menu.dx12.master.mode_raytraced_illumination", "Raytraced Illumination"),
		T("menu.dx12.master.mode_full_native", "Full Native")
	};
	int selected = static_cast<int>(GetSelectedMode());
	if (ImGui::Combo(T("menu.dx12.master.mode", "DX12 Mode"), &selected, modes, IM_ARRAYSIZE(modes))) {
		const auto requested = static_cast<RendererMode>(selected);
		const auto previous = GetPreferredMode();
		const auto preferred = requested == RendererMode::Off ? previous : requested;
		const json preferences{ { "General", { { "DX12 Mode", std::string(DX12Native::RendererModeName(preferred)) } } } };
		// SetFeatureBootEnabled records the next shader cache's expected feature replacements.
		SetPreferredMode(preferred);
		if (globals::state->SetFeatureBootEnabled(GetShortName(), requested != RendererMode::Off, preferences)) {
			globals::state->CheckSettingsChanged({ { "General", { { "DX12 Mode", true } } }, { "Disable at Boot", { { GetShortName(), true } } } });
		} else
			SetPreferredMode(previous);
	}
	ImGui::TextDisabled(T("menu.dx12.master.active_mode", "Current session: %s"), modes[static_cast<int>(GetActiveMode())]);
	if (HasAnyPendingRestart())
		ImGui::TextDisabled(T("menu.dx12.master.restart_boot_state", "A game restart is required; the current renderer remains active until then."));
	if (GetSelectedMode() == RendererMode::RaytracedIllumination)
		ImGui::TextWrapped("%s", T("menu.dx12.master.illumination_summary", "Keeps DX11 rendering and PBR materials. Adds ray-traced shadows and indirect lighting, plus procedural water, ice and snow. Replaces Screen Space GI and Dynamic Cubemaps."));
	else if (GetSelectedMode() == RendererMode::FullNative)
		ImGui::TextWrapped("%s", T("menu.dx12.master.full_native_foundation", "Full Native keeps DX12, upscaling and optional HDR Display available. Other baseline features are disabled at startup."));
}

void DX12Control::DrawSimpleSettings()
{
	if (GetExecutionPolicy().legacyShadows) {
		ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
		bool changed = ImGui::Checkbox(T("menu.dx12.budget.enabled", "Enable dynamic budgeting"), &settings.Budget.enabled);
		ImGui::BeginDisabled(!settings.Budget.enabled);
		changed |= ImGui::SliderInt(T("menu.dx12.budget.target_fps", "Target pre-FG FPS"), &settings.Budget.targetFps, DX12::kMinTargetFps, DX12::kMaxTargetFps);
		ImGui::EndDisabled();
		if (changed)
			DX12::WorkloadBudget().Configure(settings.Budget);
	}
	if (GetExecutionPolicy().fullNative)
		Scene().DrawEyeAdaptationSettings();
	if (GetExecutionPolicy().legacyShadows) {
		ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
		Scene().DrawSettings();
	}
}

void DX12Control::DrawIlluminationSettings()
{
	auto values = GetIlluminationSettings();
	const auto slider = [](const char* label, float& value, Util::Range range, const char* format) {
		const float previous = value;
		if (!ImGui::SliderFloat(label, &value, range.minimum, range.maximum, format, ImGuiSliderFlags_AlwaysClamp))
			return false;
		value = Util::ClampFinite(value, range.minimum, range.maximum, previous);
		return true;
	};

	const auto trace = [](const char* id, DX12::IlluminationTrace& signal, bool radiance) {
		ImGui::PushID(id);
		const char* backends[]{
			T("menu.dx12.illumination.ray_query", "Inline RayQuery"),
			T("menu.dx12.illumination.pipeline", "DXR pipeline (DispatchRays)")
		};
		int selection = signal.pipeline ? 1 : 0;
		bool edited = ImGui::Combo(T("menu.dx12.illumination.traversal", "Ray traversal"), &selection, backends, IM_ARRAYSIZE(backends));
		signal.pipeline = selection != 0;
		edited |= Util::CheckboxTip(T("menu.dx12.illumination.checker", "Checkerboard"), &signal.checkerboard,
			T("menu.dx12.illumination.checker_tip", "Trace alternating pixels on the half-resolution grid. The pattern swaps each frame."));
		edited |= Util::CheckboxTip(T("menu.dx12.illumination.denoise", "Temporal denoising"), &signal.denoise,
			T("menu.dx12.illumination.denoise_tip", "Reuse matching surfaces from previous frames. FSR Ray Regeneration takes priority for radiance when available. Ray-traced ambient occlusion uses the GI denoiser."));
		ImGui::BeginDisabled(!radiance);
		edited |= Util::CheckboxTip(T("menu.dx12.illumination.regenerate", "FSR Ray Regeneration"), &signal.rayRegeneration,
			T("menu.dx12.illumination.regenerate_tip", "Reconstruct this signal with its own FidelityFX history. Uses extra GPU memory. Temporal denoising can serve as a fallback."));
		ImGui::EndDisabled();
		ImGui::PopID();
		return edited;
	};

	ImGui::SeparatorText(T("menu.dx12.illumination.gi", "Global illumination"));
	bool changed = ImGui::Checkbox(T("menu.dx12.illumination.enable_gi", "Enable diffuse GI"), &values.enableGI);
	ImGui::BeginDisabled(!values.enableGI);
	changed |= slider(T("menu.dx12.illumination.gi_strength", "GI strength"), values.giStrength, values.kStrength, "%.2f");
	changed |= slider(T("menu.dx12.illumination.gi_distance", "GI distance (game units)"), values.giDistance, values.kDistance, "%.0f");
	changed |= Util::CheckboxTip(T("menu.dx12.illumination.offscreen_gi", "Offscreen GI"), &values.offscreenGI,
		T("menu.dx12.illumination.offscreen_gi_tip", "Use each material's average color for indirect light when a surface has no recent screen sample."));
	ImGui::EndDisabled();
	ImGui::BeginDisabled(!values.TraceGI() && !values.TraceAO());
	changed |= trace("GI", values.giTrace, values.TraceGI());
	ImGui::EndDisabled();

	ImGui::SeparatorText(T("menu.dx12.illumination.ao", "Ambient occlusion"));
	const char* modes[]{
		T("menu.dx12.illumination.ao_off", "Off"),
		T("menu.dx12.illumination.ao_screen", "Screen space"),
		T("menu.dx12.illumination.ao_ray", "Ray traced")
	};
	int mode = int(values.occlusion);
	changed |= ImGui::Combo(T("menu.dx12.illumination.ao_method", "Occlusion method"), &mode, modes, IM_ARRAYSIZE(modes));
	values.occlusion = DX12::AmbientOcclusion(mode);
	Util::HoverTip(T("menu.dx12.illumination.ao_tip", "Screen space samples nearby depth. Ray traced reuses the GI ray or traces a short ray when GI is off. Both affect only ambient lighting."));
	ImGui::BeginDisabled(values.occlusion == DX12::AmbientOcclusion::Off);
	changed |= slider(T("menu.dx12.illumination.ao_radius", "AO radius (game units)"), values.aoRadius, values.kAORadius, "%.0f");
	changed |= slider(T("menu.dx12.illumination.ao_strength", "AO strength"), values.aoStrength, values.kAOStrength, "%.2f");
	ImGui::EndDisabled();

	ImGui::SeparatorText(T("menu.dx12.illumination.reflections", "Reflections"));
	changed |= ImGui::Checkbox(T("menu.dx12.illumination.enable_reflections", "Enable reflections"), &values.enableReflections);
	ImGui::BeginDisabled(!values.enableReflections);
	changed |= slider(T("menu.dx12.illumination.reflection_strength", "Reflection strength"), values.reflectionStrength, values.kStrength, "%.2f");
	changed |= slider(T("menu.dx12.illumination.reflection_distance", "Reflection distance (game units)"), values.reflectionDistance, values.kDistance, "%.0f");
	changed |= slider(T("menu.dx12.illumination.max_roughness", "Maximum surface roughness"), values.maxRoughness, values.kRoughness, "%.2f");
	Util::HoverTip(T("menu.dx12.illumination.max_roughness_tip", "Lower this to trace reflections only on smoother opaque surfaces."));
	changed |= Util::CheckboxTip(T("menu.dx12.illumination.offscreen_reflections", "Offscreen reflections"), &values.offscreenReflections,
		T("menu.dx12.illumination.offscreen_reflections_tip", "Use low-resolution diffuse textures for reflected surfaces with no recent screen sample."));
	changed |= trace("Reflections", values.reflectionTrace, true);
	changed |= ImGui::Checkbox(T("menu.dx12.illumination.water", "Trace water reflections"), &values.waterReflections);
	Util::HoverTip(T("menu.dx12.illumination.water_tip", "Water uses the same ray, checkerboard pattern and regeneration settings as other reflections. A water surface takes priority over the surface beneath it."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T("menu.dx12.illumination.shared", "Offscreen lighting"));
	ImGui::BeginDisabled(!(values.enableGI && values.offscreenGI) && !(values.enableReflections && values.offscreenReflections));
	changed |= Util::CheckboxTip(T("menu.dx12.illumination.secondary_shadows", "Trace shadows at secondary hits"), &values.secondaryShadows,
		T("menu.dx12.illumination.secondary_shadows_tip", "Trace additional visibility rays to reduce light leaking through walls in offscreen GI and reflections."));
	ImGui::EndDisabled();
	if (changed)
		illumination.store(values, std::memory_order_relaxed);
}

void DX12Control::DrawSettings()
{
	DrawModeSelector();
	if (!IsActive())
		return;
	const bool developerMode = globals::state && globals::state->IsDeveloperMode();
	if (!Util::BeginPillTabBar("##DX12Tabs"))
		return;
	if (Util::BeginPillTabItem(T("menu.dx12.tab.stats", "Stats"))) {
		if (GetExecutionPolicy().fullNative)
			Scene().DrawNativeStatistics();
		else
			Resources().DrawResourceStatus();
		Util::EndPillTabItem();
	}
	if (GetExecutionPolicy().fullNative && Util::BeginPillTabItem(T("menu.dx12.tab.materials", "Materials"))) {
		Scene().DrawMaterialSettings();
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.tab.settings", "Settings"))) {
		DrawSimpleSettings();
		Util::EndPillTabItem();
	}
	if (ExecutesRaytracedIllumination() && Util::BeginPillTabItem(T("menu.dx12.tab.illumination", "Illumination"))) {
		DrawIlluminationSettings();
		Util::EndPillTabItem();
	}
	if (GetExecutionPolicy().fullNative && Util::BeginPillTabItem(T("menu.dx12.tab.ray_tracing", "Ray Tracing"))) {
		Scene().DrawRaySettings();
		Util::EndPillTabItem();
	}
	if (GetExecutionPolicy().fullNative && Util::BeginPillTabItem(T("menu.dx12.tab.radiance_cache", "Radiance Cache"))) {
		Scene().DrawRadianceCacheSettings();
		Util::EndPillTabItem();
	}
	if (IsActive() && developerMode && Util::BeginPillTabItem(T("menu.dx12.tab.dev", "Dev"))) {
		const auto budget = DX12::WorkloadBudget().Snapshot();
		ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
		ImGui::Text(T("menu.dx12.budget.fps_stats", "Pre-FG FPS %.1f / %d"), budget.fps, budget.settings.targetFps);
		ImGui::Text(T("menu.dx12.budget.stage_stats", "Workload stage %u / %u"), budget.stage, DX12::kMaximumWorkloadStage);
		ImGui::Text(T("menu.dx12.budget.pressure_stats", "Requested: %u | Applied pressure: %.2f"), budget.requestedStage, budget.appliedPressure);
		ImGui::Text(T("menu.dx12.budget.frame_time_stats", "Fast / slow frame time: %.2f / %.2f ms"), budget.fastMs, budget.slowMs);
		ImGui::Text(T("menu.dx12.budget.skip_stats", "Skipped light updates %llu / rigid updates %llu"),
			static_cast<unsigned long long>(budget.skippedLights), static_cast<unsigned long long>(budget.skippedMovers));
		if (const auto inventory = NativeLLF::Get().GetLatest())
			ImGui::Text(T("menu.dx12.budget.admission_stats", "Visual lights %u admitted / %u excluded / %u eligible"),
				static_cast<unsigned>(inventory->sources.size()), inventory->adaptiveExcluded, inventory->adaptiveEligible);
		for (size_t i = 0; i < DX12::kEngineWorkCount; ++i) {
			const auto& work = budget.engineWork[i];
			ImGui::Text(T("menu.dx12.budget.engine_work_stats", "%s: %llu admitted / %llu skipped"),
				DX12::kEngineWorkNames[i], static_cast<unsigned long long>(work.admitted), static_cast<unsigned long long>(work.skipped));
		}
		if (budget.settings.enabled && budget.stage == DX12::kMaximumWorkloadStage && budget.fps < budget.settings.targetFps * DX12::kOverloadFpsFraction)
			ImGui::TextDisabled("%s", T("menu.dx12.budget.minimum_fps", "Maximum workload reduction; target not reached."));
		ImGui::SeparatorText(T("menu.dx12.tab.resources", "Resources"));
		Resources().DrawSettings();
		Resources().DrawDevResourceStatus();
		Scene().DrawDevSettings();
		if (const auto* composite = GetComposite()) {
			const auto status = composite->GetStatistics();
			ImGui::SeparatorText("NativeComposite");
			ImGui::Text("Frame %u | Generation %llu | %u x %u", status.identity.frame,
				static_cast<unsigned long long>(status.identity.generation), status.extent.width, status.extent.height);
			ImGui::Text("Resources: %s | Executions: %llu | Skipped composition: %llu",
				status.resourcesReady ? "Ready" : "Unavailable", static_cast<unsigned long long>(status.executions),
				static_cast<unsigned long long>(status.skipped));
			ImGui::Text("Outputs ready %u / pending %u | Invalidated %llu", status.readyOutputs, status.pendingOutputs,
				static_cast<unsigned long long>(status.invalidated));
		}
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
}

std::vector<std::pair<std::string_view, std::string_view>> DX12Control::GetShaderDefineOptions()
{
	const auto policy = GetExecutionPolicy();
	if (!policy.rasterLightDelivery)
		return {};
	if (policy.raytracedIllumination)
		return { { "NATIVE_LLF", "1" }, { DX12Native::kIlluminationDefine, "1" } };
	return { { "NATIVE_LLF", "1" } };
}

std::vector<std::string_view> DX12Control::GetPixelOnlyShaderDefines()
{
	return { "NATIVE_LLF", DX12Native::kIlluminationDefine };
}

std::string_view DX12Control::GetPixelShaderCacheSuffix(RE::BSShader::Type a_type)
{
	if (!loaded || !HasShaderDefine(a_type))
		return {};
	if (GetExecutionPolicy().raytracedIllumination)
		return a_type == RE::BSShader::Type::Lighting ? "-NativeLLF-RTGI-Od" : "-NativeLLF-RTGI";
	return a_type == RE::BSShader::Type::Lighting ? "-NativeLLF-Od" : "-NativeLLF";
}

void DX12Control::LoadSettings(json& input)
{
	const Settings defaults{};
	settings.Budget.enabled = input.value("DynamicBudget", defaults.Budget.enabled);
	settings.Budget.targetFps = std::clamp(input.value("TargetPreFGFPS", defaults.Budget.targetFps), DX12::kMinTargetFps, DX12::kMaxTargetFps);
	illumination.store(input.value("RaytracedIllumination", DX12::IlluminationSettings{}), std::memory_order_relaxed);
	if (globals::game::isVR) {
		loaded = false;
		return;
	}
	if (!loaded)
		return;
	auto native = input.value("NativeLLF", json::object());
	auto resources = input.value("Resources", json::object());
	auto scene = input.value("NativeScene", json::object());
	const auto current = session.load(std::memory_order_acquire);
	if (current == SessionState::Stopped)
		return;
	if (current == SessionState::Inactive) {
		const auto policy = DX12Native::RendererPolicy(GetPreferredMode());
		probedAdapter = ProbeEngineAdapter(policy);
		auto candidate = std::make_unique<Services>();
		candidate->resources.LoadSettings(resources);
		candidate->scene.LoadSettings(scene, policy.legacyShadows);
		candidate->lighting.LoadSettings(native);
		if (policy.fullNative) {
			candidate->composite = std::make_unique<NativeComposite::Composite>();
			candidate->camera = std::make_unique<DX12Native::NativeCamera>();
			candidate->textures = std::make_unique<NativeTextures::Catalog>();
		}
		DX12::WorkloadBudget().Configure(DX12::BudgetForRenderer(settings.Budget, policy.fullNative));
		if (policy.rasterLightDelivery)
			ClusteredLighting::SelectNativeRenderer();
		services = std::move(candidate);
		modeBootSnapshot.LatchIfNeeded(modeSettings);
		session.store(SessionState::Active, std::memory_order_release);
		logger::info("DX12 renderer mode: {}", DX12Native::RendererModeName(GetActiveMode()));
		if (services->composite)
			logger::info("NativeComposite initialized (experimental diagnostic integration)");
	} else {
		DX12::WorkloadBudget().Configure(DX12::BudgetForRenderer(settings.Budget, GetExecutionPolicy().fullNative));
		Lighting().LoadSettings(native);
		Resources().LoadSettings(resources);
		Scene().LoadSettings(scene, GetExecutionPolicy().legacyShadows);
	}
}

void DX12Control::SaveSettings(json& output)
{
	output = { { "DynamicBudget", settings.Budget.enabled },
		{ "TargetPreFGFPS", settings.Budget.targetFps },
		{ "RaytracedIllumination", GetIlluminationSettings() } };
	NativeLLF::LightingFeature::SaveSettings(output["NativeLLF"], services ? &services->lighting : nullptr);
	DX12Resources::SaveSettings(output["Resources"], services ? &services->resources : nullptr);
	DX12NativeScene::SaveSettings(output["NativeScene"], services ? &services->scene : nullptr);
}

void DX12Control::RestoreDefaultSettings()
{
	json defaults = json::object();
	LoadSettings(defaults);
}

void DX12Control::OnRuntimeDisabled()
{
	auto expected = SessionState::Active;
	if (!session.compare_exchange_strong(expected, SessionState::Stopped, std::memory_order_acq_rel))
		return;
	if (globals::shaderCache)
		globals::shaderCache->StopNativePipelineStartup();
	ShutdownComposite();
	if (services->textures)
		services->textures->Reset();
	NativeLLF::Get().Reset();
	Scene().OnRuntimeDisabled();
	Resources().OnRuntimeDisabled();
	DX12::ShutdownTaskScheduler();
}

void DX12Control::OnGameWindowClose()
{
	ShutdownComposite();
	DX12::ShutdownTaskScheduler();
}

void DX12Control::RegisterUxActions()
{
	FEATURE_QUERY("mode", "Current and next-boot DX12 renderer modes. Params: none.",
		([](const Feature*, const json&) -> json {
			const auto& control = globals::features::dx12Control;
			return { { "active", std::string(DX12Native::RendererModeName(control.GetActiveMode())) },
				{ "selected", std::string(DX12Native::RendererModeName(control.GetSelectedMode())) },
				{ "restartPending", control.HasAnyPendingRestart() },
				{ "loadedFeatures", Feature::GetLoadedFeatureNames() } };
		}));
	if (!IsActive())
		return;
	if (ExecutesRaytracedIllumination()) {
		FEATURE_QUERY("illumination", "Current Raytraced Illumination GI, reflection, occlusion, denoising and secondary shadow settings. Params: none.",
			[](const Feature*, const json&) -> json { return globals::features::dx12Control.GetIlluminationSettings(); });
	}
	if (GetNativeCamera()) {
		FEATURE_QUERY("camera", "Immutable Full Native world camera diagnostics. Params: none.",
			([](const Feature*, const json&) -> json {
				const auto* camera = globals::features::dx12Control.GetNativeCamera();
				const auto view = camera ? camera->Get() : nullptr;
				const auto pose = camera ? camera->GetPose() : nullptr;
				if (!view)
					return { { "published", false }, { "poseObserved", bool(pose) } };
				return { { "published", true }, { "poseObserved", bool(pose) }, { "frame", view->identity.frame },
					{ "generation", view->identity.generation }, { "revision", view->revision },
					{ "width", view->renderExtent.width }, { "height", view->renderExtent.height },
					{ "historyValid", view->historyValid }, { "reversedDepth", view->reversedDepth } };
			}));
	}
	if (GetComposite()) {
		FEATURE_QUERY("composite", "NativeComposite pre-upscale boundary diagnostics. Params: none.",
			([](const Feature*, const json&) -> json {
				const auto* composite = globals::features::dx12Control.GetComposite();
				if (!composite)
					return { { "active", false } };
				const auto s = composite->GetStatistics();
				return { { "active", !s.stopped }, { "resourcesReady", s.resourcesReady },
					{ "frame", s.identity.frame }, { "generation", s.identity.generation },
					{ "width", s.extent.width }, { "height", s.extent.height }, { "loading", s.loading },
					{ "executions", s.executions }, { "skipped", s.skipped }, { "duplicateBoundaries", s.duplicateBoundaries },
					{ "readyOutputs", s.readyOutputs }, { "pendingOutputs", s.pendingOutputs }, { "invalidated", s.invalidated },
					{ "consumedOutputs", s.consumedOutputs }, { "compositionDispatches", 0 }, { "interopCopies", s.interopCopies },
					{ "interopLogicalBytes", s.interopLogicalBytes }, { "gpuWaits", s.gpuWaits }, { "signalFailures", s.signalFailures } };
			}));
	}
	if (GetNativeTextures()) {
		FEATURE_QUERY("textures", "Full Native authored texture source diagnostics. Params: none.",
			([](const Feature*, const json&) -> json {
				const auto* catalog = globals::features::dx12Control.GetNativeTextures();
				return catalog ? catalog->GetStatus() : json{ { "active", false } };
			}));
	}
	FEATURE_QUERY("status", "Native shadow pipeline readiness, grid and published TLAS counts. Params: none.",
		[](const Feature*, const json&) -> json { return globals::features::dx12NativeScene().GetStatus(); });
	FEATURE_QUERY("inventory", "Returns the current native light inventory counts and frame. Params: none.",
		([](const Feature*, const json&) {
			const auto snapshot = NativeLLF::Get().GetLatest();
			if (!snapshot)
				return json::object();
			auto status = NativeLLF::InventoryStatus(*snapshot);
			status["lights"] = snapshot->sources.size();
			status["particles"] = snapshot->particleCount;
			status["backgroundGroupingPublications"] = snapshot->backgroundGroupingPublications;
			return status;
		}));
}

void DX12Control::PostPostLoad()
{
	if (!IsActive())
		return;
	ShadowCasterManager::InstallEngineShadowGuards();
	Lighting().PostPostLoad();
	Scene().PostPostLoad();
	if (GetComposite())
		Upscaling::InstallPreUpscaleHook();
	if (GetNativeTextures())
		NativeTextures::InstallMaterialSubstitution();
}

void DX12Control::DataLoaded()
{
	if (!IsActive())
		return;
	Lighting().DataLoaded();
	Resources().DataLoaded();
	if (GetNativeTextures()) {
		globals::features::skin.DataLoaded();
		globals::features::subsurfaceScattering.DataLoaded();
		globals::features::wetnessEffects.CalibrateRainDensity();
	}
}

NativeComposite::Composite* DX12Control::GetComposite() const
{
	return IsActive() ? services->composite.get() : nullptr;
}

DX12Native::NativeCamera* DX12Control::GetNativeCamera() const
{
	return IsActive() ? services->camera.get() : nullptr;
}

NativeTextures::Catalog* DX12Control::GetNativeTextures() const
{
	return IsActive() ? services->textures.get() : nullptr;
}

void DX12Control::ObserveNativeCamera(const DX12Native::CameraStateEntry& entry)
{
	if (auto* camera = GetNativeCamera())
		camera->ObserveBuilt(entry, services->composite->GetStatistics().identity.generation);
}

void DX12Control::PublishNativeCamera(bool required)
{
	if (auto* camera = GetNativeCamera())
	{
		ZoneScopedN("DX12.Engine.PublishNativeCamera");
		DX12Native::Stats::EngineInterval publication(DX12Native::Stats::publishMs, "DX12.Engine.CameraPublicationMs", GetExecutionPolicy().fullNative);
		const auto* cell = Util::GetPlayerCell();
		const auto* playerCamera = globals::game::playerCamera;
		const NativeComposite::FrameContext context{
			cell ? cell->GetFormID() : 0u,
			playerCamera ? reinterpret_cast<uintptr_t>(playerCamera->currentState.get()) : 0u,
			static_cast<uint32_t>(globals::features::upscaling.GetUpscaleMethod())
		};
		camera->Publish(services->composite->PrepareFrame(context, required));
		const auto snapshot = camera->Get();
		if (snapshot && globals::game::graphicsState && snapshot->identity.frame == globals::game::graphicsState->GetFrameCount() &&
			services->composite->NeedsFrame(snapshot->identity))
			Scene().OfferPrimaryDiagnostic(snapshot, services->composite->GetStatistics().colorFormat, required);
	}
}

// Display continuity belongs to the current world, even when the camera
// producer missed this frame. Temporal consumers still require exact guides.
void DX12Control::BindNativeWorldContext(uint32_t frame)
{
	const auto* composite = GetComposite();
	if (!composite || Scene().EffectivePrimaryMode() != DX12Native::kPrimaryRendered)
		return;
	const auto stats = composite->GetStatistics();
	if (stats.loading || stats.stopped)
		return;
	const auto* cell = Util::GetPlayerCell();
	globals::features::upscaling.dx12SwapChain.SetNativeWorldContext(frame, stats.identity.generation,
		cell ? cell->GetFormID() : 0u);
}

void DX12Control::OnPreUpscale()
{
	auto& upscaling = globals::features::upscaling;
	if (globals::game::graphicsState)
		upscaling.fidelityFX.DiscardStaleNativeFrameGeneration(globals::game::graphicsState->GetFrameCount());
	if (auto* composite = GetComposite()) {
		const bool fullNative = GetExecutionPolicy().fullNative;
		ZoneScopedN("DX12.Engine.PreUpscale");
		DX12Native::Stats::EngineInterval interval(DX12Native::Stats::preUpscaleMs, "DX12.Engine.PreUpscaleMs", fullNative);
		if (fullNative && globals::game::graphicsState)
			DX12Native::Stats::ObserveFrame(globals::game::graphicsState->GetFrameCount());
		const bool compatibility = upscaling.IsNativeCompatibilityView();
		if (composite->SetCompatibility(compatibility)) {
			Scene().ResetPrimaryDiagnostic();
			if (auto* camera = GetNativeCamera())
				camera->Invalidate();
		}
		if (compatibility) {
			upscaling.frameGenerationPrepared = false;
			if (upscaling.ShouldUseNativeFsrInputRoute())
				(void)composite->RunRuntimeUpscaling(true);
			return; // Menu color belongs to the non-RT compatibility producer.
		}
		const bool diagnostic = Scene().WantsPrimaryDiagnostic();
		if (diagnostic)
			PublishNativeCamera(true);
		const auto* nativeCamera = GetNativeCamera();
		const auto view = nativeCamera ? nativeCamera->Get() : nullptr;
		if (diagnostic && globals::game::graphicsState)
			BindNativeWorldContext(globals::game::graphicsState->GetFrameCount());
		// Resolve frame-generation eligibility while the visibility worker records.
		const bool prepareFG = upscaling.loaded && upscaling.ShouldPrepareFrameGeneration() &&
			!upscaling.dx12SwapChain.useDLSSG;
		const bool nativeUpscale = upscaling.ShouldUseNativeFsrInputRoute();
		if (!diagnostic)
			Scene().ResetPrimaryDiagnostic();
		else if (view && globals::game::graphicsState && view->identity.frame == globals::game::graphicsState->GetFrameCount() &&
			composite->NeedsFrame(view->identity))
			Scene().PublishPrimaryDiagnostic(*view, *composite);
		// NC owns both temporal consumers. FG is independent of the FSR setting;
		// unsupported providers and menu frames never consume baseline world guides.
		if (!composite->Execute(view ? view->revision : 0, diagnostic, nativeUpscale, prepareFG))
			return;
		upscaling.frameGenerationPrepared = false;
		if (prepareFG && view) {
			if (auto frame = composite->TakeFrameGenerationFrame(view->identity.frame))
				upscaling.frameGenerationPrepared = upscaling.fidelityFX.PrepareNativeFrameGeneration(*frame);
		}
		if (nativeUpscale && !composite->RunRuntimeUpscaling(false))
			upscaling.frameGenerationPrepared = false;
		if (auto* camera = GetNativeCamera()) {
			const auto snapshot = camera->Get();
			if (snapshot && snapshot->identity.generation != composite->GetStatistics().identity.generation)
				camera->Invalidate();
		}
	}
}

void DX12Control::ShutdownComposite()
{
	if (UsesNativeLLF() && services->composite) {
		services->camera->Shutdown();
		services->composite->Shutdown();
	}
}

void DX12Control::PreCreateRenderTargets()
{
	if (auto* composite = GetComposite())
		composite->Invalidate();
	if (auto* camera = GetNativeCamera())
		camera->Invalidate();
}

void DX12Control::GameReset()
{
	if (auto* composite = GetComposite())
		composite->Invalidate();
	if (auto* camera = GetNativeCamera())
		camera->Invalidate();
}

void DX12Control::SetupResources()
{
	if (UsesNativeLLF() && globals::d3d::device) {
		winrt::com_ptr<IDXGIDevice> dxgiDevice;
		winrt::com_ptr<IDXGIAdapter> adapter;
		DXGI_ADAPTER_DESC desc{};
		if (SUCCEEDED(globals::d3d::device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) && SUCCEEDED(dxgiDevice->GetAdapter(adapter.put())) &&
			SUCCEEDED(adapter->GetDesc(&desc)) && (desc.AdapterLuid.LowPart != probedAdapter.LowPart || desc.AdapterLuid.HighPart != probedAdapter.HighPart))
			logger::warn("[DX12] The game's device is on another adapter than the one checked at start; native DX12 may fail on it");
	}
	if (UsesNativeLLF())
		Lighting().SetupResources();
	if (auto* composite = GetComposite())
		composite->Invalidate();
	if (auto* camera = GetNativeCamera())
		camera->Invalidate();
}

void DX12Control::OnPreShadowMapsComplete()
{
	if (ExecutesLegacyShadows())
		Scene().DispatchNativeVisibility();
}

void DX12Control::OnWorldCameraBuilt(RE::BSGraphics::CameraStateData& a_entry, bool a_jitter)
{
	if (globals::game::isVR || !GetExecutionPolicy().nativeCamera)
		return;
	if (auto entry = DX12Native::ReadCameraStateEntry(a_entry, a_jitter)) {
		if (GetExecutionPolicy().fullNative)
			ObserveNativeCamera(*entry);
		else
			Scene().OnWorldCameraBuilt(*entry, a_jitter);
	}
}

void DX12Control::OnWorldCameraPublished()
{
	if (globals::game::isVR || !GetExecutionPolicy().nativeCamera)
		return;
	if (GetExecutionPolicy().fullNative)
		PublishNativeCamera();
	else
		Scene().OnWorldCameraPublished();
}

void DX12Control::OnFrameJitterReady()
{
	if (!globals::game::isVR && ExecutesLegacyShadows())
		Scene().OnFrameJitterReady();
}

void DX12Control::Prepass()
{
	if (UsesNativeLLF())
		Lighting().Prepass();
}

void DX12Control::Reset()
{
	if (!UsesNativeLLF())
		return;
	Lighting().Reset();
	if (IsActive())
		Resources().Reset();
}

void DX12Control::PreShadowMaps()
{
	if (!UsesNativeLLF())
		return;
	DX12Native::Stats::EngineInterval capture(DX12Native::Stats::captureMs, "DX12.Engine.PreShadowMapsMs", GetExecutionPolicy().fullNative);
	Lighting().PreShadowMaps();
	if (IsActive()) {
		Resources().PreShadowMaps();
		Scene().PreShadowMaps();
		Scene().PumpNativeTextures();
		if (Scene().WantsPrimaryDiagnostic())
			PublishNativeCamera();
	}
}

bool DX12Control::ShouldSkipRenderPass(const RE::BSRenderPass* pass)
{
	if (!pass || !Util::IsShadowMapPass())
		return false;
	if (ShadowCasterManager::EngineShadowResetPending())
		return true;
	const bool freed = Util::IsRenderPassFreed(pass, Util::PassCheck::AttachedGeometry);
	if (freed) {
		static std::atomic<uint32_t> skipped{ 0 };
		if (const auto count = skipped.fetch_add(1, std::memory_order_relaxed) + 1; count <= 3 || count % 1000 == 0)
			logger::warn("[DX12] Skipped a shadow draw with freed geometry (total {})", count);
	}
	return freed;
}

std::function<void()> DX12Control::OnRenderPassBegin(const RE::BSRenderPass* pass)
{
	if (!IsActive())
		return nullptr;
	if (GetExecutionPolicy().raytracedIllumination)
		DX12::UpdateIlluminationMaterial(pass);
	return Scene().OnRenderPassBegin(pass);
}

void DX12Control::OnOpaqueRasterReady()
{
	if (IsActive()) {
		DX12Native::Stats::EngineInterval opaque(DX12Native::Stats::opaqueMs, "DX12.Engine.OpaqueMs", GetExecutionPolicy().fullNative);
		Scene().OnOpaqueRasterReady();
		if (Scene().WantsPrimaryDiagnostic())
			PublishNativeCamera();
	}
}

void DX12Control::OnLoadingMenuEvent(bool opening)
{
	if (!IsActive())
		return;
	if (auto* composite = GetComposite())
		composite->SetLoading(opening);
	if (auto* camera = GetNativeCamera())
		camera->SetLoading(opening);
	if (auto* textures = GetNativeTextures(); opening && textures)
		textures->Reset();
	Resources().OnLoadingMenuEvent(opening);
	Scene().OnLoadingMenuEvent(opening);
}

void DX12Control::OnSceneTransitionReset(bool opening)
{
	if (!UsesNativeLLF())
		return;
	if (opening)
		ShadowCasterManager::InvalidateEngineShadowBatches();
	Lighting().OnSceneTransitionReset(opening);
	if (IsActive()) {
		Resources().OnSceneTransitionReset(opening);
		Scene().OnSceneTransitionReset(opening);
	}
}

void DX12Control::DrawOverlay()
{
	if (IsActive())
		Scene().DrawOverlay();
}

bool DX12Control::IsOverlayVisible() const
{
	return IsActive() && services->scene.IsOverlayVisible();
}

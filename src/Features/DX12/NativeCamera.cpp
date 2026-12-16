#include "NativeCamera.h"
#include "NativeCameraPolicy.h"

#include "DX12Control.h"
#include "DX12NativeScene.h"
#include "Features/ReverseZ.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/TracyZones.h"

#include <cmath>
#include <cstring>

namespace DX12Native
{
	std::optional<CameraStateEntry> ReadCameraStateEntry(RE::BSGraphics::CameraStateData& entry, bool jittered)
	{
		if (globals::game::isVR)
			return std::nullopt;
		const auto* view = entry.GetViewData();
		const auto* runtime = entry.GetFlatRuntimeData();
		if (!view || !runtime)
			return std::nullopt;
		return CameraStateEntry{ *view, runtime->posAdjust, runtime->previousPosAdjust, jittered };
	}

	std::optional<CameraStateEntry> GetWorldCameraStateEntry()
	{
		if (globals::game::isVR)
			return std::nullopt;
		auto* entry = Util::FindWorldCameraEntry();
		if (!entry)
			return std::nullopt;
		const bool jittered = globals::game::graphicsState->FindCameraDataCache(RE::Main::WorldRootCamera(), true) == entry;
		return ReadCameraStateEntry(*entry, jittered);
	}

	namespace
	{
		bool WorldContext()
		{
			return globals::state && globals::game::graphicsState && !globals::game::isVR &&
			       !globals::state->IsMainOrLoadingMenuOpen() && !globals::state->isMapMenuOpen && !Util::IsFirstPersonPass() &&
			       !(globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections));
		}

		bool SamePosition(const RE::NiPoint3& a, const RE::NiPoint3& b)
		{
			return a.x == b.x && a.y == b.y && a.z == b.z;
		}

		bool SameEntry(const CameraStateEntry& a, const CameraStateEntry& b)
		{
			return a.useJitter == b.useJitter &&
			       std::memcmp(&a.viewData.viewMat, &b.viewData.viewMat, sizeof(a.viewData.viewMat)) == 0 &&
			       std::memcmp(&a.viewData.viewProjMat, &b.viewData.viewProjMat, sizeof(a.viewData.viewProjMat)) == 0 &&
			       std::memcmp(&a.viewData.viewProjMatrixUnjittered, &b.viewData.viewProjMatrixUnjittered, sizeof(a.viewData.viewProjMatrixUnjittered)) == 0 &&
			       std::memcmp(&a.viewData.previousViewProjMatrixUnjittered, &b.viewData.previousViewProjMatrixUnjittered, sizeof(a.viewData.previousViewProjMatrixUnjittered)) == 0 &&
			       SamePosition(a.posAdjust, b.posAdjust) && SamePosition(a.previousPosAdjust, b.previousPosAdjust);
		}

		struct BSGraphics_State_BuildCameraStateData
		{
			static void thunk(RE::BSGraphics::State* a_state, void* a_entry, RE::NiCamera* a_camera, char a_jitter)
			{
				func(a_state, a_entry, a_camera, a_jitter);
				if (globals::features::reverseZ.IsActive())
					globals::features::reverseZ.ApplyReverseProjection(a_entry, a_camera);
				auto& control = globals::features::dx12Control;
				if (!globals::game::isVR && control.GetExecutionPolicy().nativeCamera &&
				    a_state == globals::game::graphicsState && a_camera && a_camera == RE::Main::WorldRootCamera() && a_entry) {
					if (auto entry = ReadCameraStateEntry(*static_cast<RE::BSGraphics::CameraStateData*>(a_entry), a_jitter != 0)) {
						if (control.GetExecutionPolicy().fullNative)
							control.ObserveNativeCamera(*entry);
						else
							globals::features::dx12NativeScene().OnWorldCameraBuilt(*entry, a_jitter != 0);
					}
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSGraphics_State_SetCameraData
		{
			static void thunk(RE::BSGraphics::State* a_state, const RE::NiCamera* a_camera, std::uint32_t a_flags)
			{
				const bool renderingCubemap = globals::state && (globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)) != 0;
				auto& reverseZ = globals::features::reverseZ;
				const bool reverse = reverseZ.IsActive();
				if (reverse)
					reverseZ.BeforeCameraPublication(a_camera, renderingCubemap);
				func(a_state, a_camera, a_flags);
				if (reverse)
					reverseZ.AfterCameraPublication(a_camera, renderingCubemap);
				auto& control = globals::features::dx12Control;
				if (!globals::game::isVR && !renderingCubemap && control.GetExecutionPolicy().nativeCamera &&
				    a_state == globals::game::graphicsState && a_camera && a_camera == RE::Main::WorldRootCamera()) {
					if (control.GetExecutionPolicy().fullNative)
						control.PublishNativeCamera();
					else
						globals::features::dx12NativeScene().OnWorldCameraPublished();
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallWorldCameraHooks()
	{
		static std::once_flag installed;
		std::call_once(installed, [] {
			stl::detour_thunk<BSGraphics_State_BuildCameraStateData>(REL::RelocationID(75711, 77520));
			stl::detour_thunk<BSGraphics_State_SetCameraData>(REL::RelocationID(75694, 77503));
			logger::info("Installed shared world camera build and publication hooks");
		});
	}

	void NativeCamera::ObserveBuilt(const CameraStateEntry& entry, uint64_t generation)
	{
		if (!WorldContext())
			return;
		std::scoped_lock lock(mutex);
		if (loading || stopped)
			return;
		const NativeComposite::FrameIdentity identity{ globals::game::graphicsState->GetFrameCount(), generation };
		const auto previous = GetPose();
		if (previous && previous->identity == identity &&
		    ((previous->entry.useJitter && !entry.useJitter) || SameEntry(previous->entry, entry)))
			return;
		pose.store(std::make_shared<const NativeCameraPose>(NativeCameraPose{ identity, entry }), std::memory_order_release);
	}

	void NativeCamera::Publish(uint64_t generation)
	{
		ZoneScopedN("NativeCamera::Publish");
		if (!globals::state || !globals::game::graphicsState || globals::game::isVR ||
			globals::state->IsMainOrLoadingMenuOpen() || globals::state->isMapMenuOpen)
			return;
		std::scoped_lock lock(mutex);
		if (loading || stopped)
			return;
		auto* graphics = globals::game::graphicsState;
		const auto frame = graphics->GetFrameCount();
		// The typed world-camera cache is authoritative, regardless of the currently bound
		// raster pass or its projection conversion. Fall back to the early world pose.
		auto entry = GetWorldCameraStateEntry();
		if (!entry)
			if (const auto early = GetPose(); early && early->identity.frame == frame)
				entry = early->entry;
		if (!entry)
			return;
		const auto output = globals::state->screenSize;
		const auto extent = Util::ConvertToDynamic(output, true);
		if (!std::isfinite(extent.x) || !std::isfinite(extent.y) || !std::isfinite(output.x) || !std::isfinite(output.y) ||
		    extent.x <= 0 || extent.y <= 0 || output.x <= 0 || output.y <= 0)
			return;
		const NativeComposite::Extent renderExtent{ uint32_t(extent.x), uint32_t(extent.y) };
		const NativeComposite::Extent outputExtent{ uint32_t(output.x), uint32_t(output.y) };
		const auto jitterX = graphics->projectionPosScaleX, jitterY = graphics->projectionPosScaleY;
		const auto current = Get();
		const NativeComposite::FrameIdentity identity{ frame, generation };
		if (const auto early = GetPose(); !early || early->identity != identity)
			pose.store(std::make_shared<const NativeCameraPose>(NativeCameraPose{ identity, *entry }), std::memory_order_release);
		if (current && current->identity == identity && current->renderExtent == renderExtent &&
		    current->outputExtent == outputExtent && current->jitterX == jitterX && current->jitterY == jitterY && SameEntry(current->entry, *entry))
			return;
		if (!current || current->identity != identity)
			previousFrame = current;
		auto next = std::make_shared<NativeCameraSnapshot>();
		next->identity = identity;
		next->revision = ++revision;
		next->entry = *entry;
		next->renderExtent = renderExtent;
		next->outputExtent = outputExtent;
		next->jitterX = jitterX;
		next->jitterY = jitterY;
		next->reversedDepth = globals::features::reverseZ.IsActive();
		const auto& previous = previousFrame;
		next->historyValid = previous && CameraHistoryCompatible(previous->identity, identity, previous->renderExtent, renderExtent,
			globals::state->ShouldResetHistory()) && previous->outputExtent == outputExtent && previous->reversedDepth == next->reversedDepth;
		next->previousJitterX = next->historyValid ? previous->jitterX : jitterX;
		next->previousJitterY = next->historyValid ? previous->jitterY : jitterY;
		next->inverseView = entry->viewData.viewMat.Invert();
		next->projection = next->inverseView * entry->viewData.viewProjMat;
		next->inverseProjection = next->projection.Invert();
		next->unjitteredProjection = next->inverseView * entry->viewData.viewProjMatrixUnjittered;
		next->inverseUnjitteredProjection = next->unjitteredProjection.Invert();
		auto& temporal = next->temporal;
		temporal.jitterX = jitterX * float(renderExtent.width) * 0.5f;
		temporal.jitterY = -jitterY * float(renderExtent.height) * 0.5f;
		temporal.nearPlane = *globals::game::cameraNear;
		temporal.farPlane = *globals::game::cameraFar;
		temporal.verticalFov = Util::GetVerticalFOVRad();
		temporal.frameTimeMs = *globals::game::deltaTime * 1000.f;
		temporal.preExposure = globals::state->preExposure;
		const auto view = next->inverseView.Transpose();
		temporal.right = { view._11, view._12, view._13 };
		temporal.up = { view._21, view._22, view._23 };
		temporal.forward = { view._31, view._32, view._33 };
		temporal.position = { entry->posAdjust.x, entry->posAdjust.y, entry->posAdjust.z };
		published.store(std::move(next), std::memory_order_release);
	}

	void NativeCamera::InvalidateLocked()
	{
		previousFrame.reset();
		pose.store({}, std::memory_order_release);
		published.store({}, std::memory_order_release);
	}

	void NativeCamera::Invalidate()
	{
		std::scoped_lock lock(mutex);
		InvalidateLocked();
	}

	void NativeCamera::SetLoading(bool opening)
	{
		std::scoped_lock lock(mutex);
		if (loading != opening) {
			loading = opening;
			InvalidateLocked();
		}
	}

	void NativeCamera::Shutdown()
	{
		std::scoped_lock lock(mutex);
		stopped = true;
		InvalidateLocked();
	}
}

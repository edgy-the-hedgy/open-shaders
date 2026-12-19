#pragma once

#include "Globals.h"
#include "Features/NativeComposite/NativeCompositeTypes.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace DX12Native
{
	// Flat world-camera snapshot copied from CommonLib's typed camera table for native scene publication.
	struct CameraStateEntry
	{
		RE::BSGraphics::ViewData viewData;
		RE::NiPoint3 posAdjust;
		RE::NiPoint3 previousPosAdjust;
		bool useJitter;
	};

	[[nodiscard]] std::optional<CameraStateEntry> ReadCameraStateEntry(RE::BSGraphics::CameraStateData& entry, bool jittered);
	[[nodiscard]] std::optional<CameraStateEntry> GetWorldCameraStateEntry();

	// Rebuild the world camera constants independently of the current render view.
	[[nodiscard]] globals::FrameBuffer BuildWorldCameraFrameBuffer(const CameraStateEntry& entry);
}

namespace DX12Native
{
	using CameraMatrix = std::remove_cvref_t<decltype(std::declval<RE::BSGraphics::ViewData>().viewMat)>;

	struct NativeCameraPose
	{
		NativeComposite::FrameIdentity identity;
		CameraStateEntry entry;
	};

	struct NativeCameraSnapshot
	{
		NativeComposite::FrameIdentity identity;
		uint64_t revision = 0;
		CameraStateEntry entry;
		CameraMatrix inverseView, projection, inverseProjection, unjitteredProjection, inverseUnjitteredProjection;
		NativeComposite::Extent renderExtent, outputExtent;
		float jitterX = 0, jitterY = 0, previousJitterX = 0, previousJitterY = 0;
		bool reversedDepth = false, historyValid = false, historyReset = false;
		NativeComposite::TemporalParameters temporal;
	};

	/** @brief Installs the shared world camera interception for native rendering and ReverseZ. */
	void InstallWorldCameraHooks();

	class NativeCamera
	{
	public:
		/** @brief Publishes the earliest valid world pose without deriving ray constants. */
		void ObserveBuilt(const CameraStateEntry& entry, uint64_t generation);
		/** @brief Publishes the finalized world camera independently of geometry and lights. */
		void Publish(uint64_t generation);
		/** @brief Acquires the immutable pose without reading engine state. */
		std::shared_ptr<const NativeCameraPose> GetPose() const { return pose.load(std::memory_order_acquire); }
		/** @brief Acquires the finalized immutable snapshot without reading engine state. */
		std::shared_ptr<const NativeCameraSnapshot> Get() const { return published.load(std::memory_order_acquire); }
		/** @brief Clears history on resource or scene changes. */
		void Invalidate();
		/** @brief Invalidates and suspends capture across loading transitions. */
		void SetLoading(bool opening);
		/** @brief Invalidates and stops camera publication. */
		void Shutdown();

	private:
		void InvalidateLocked();
		std::mutex mutex;
		bool loading = false, stopped = false;
		uint64_t revision = 0;
		std::shared_ptr<const NativeCameraSnapshot> previousFrame;
		std::atomic<std::shared_ptr<const NativeCameraPose>> pose;
		std::atomic<std::shared_ptr<const NativeCameraSnapshot>> published;
	};
}

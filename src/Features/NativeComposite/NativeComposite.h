#pragma once

#include "NativeCompositeTypes.h"
#include "BaselineEffects.h"

#include <array>
#include <cstddef>
#include <d3d11_4.h>
#include <d3d12.h>
#include <memory>
#include <mutex>
#include <variant>
#include <winrt/base.h>

namespace NativeComposite
{
	// The variant identifies the producing API without a second, potentially contradictory tag.
	using Resource = std::variant<winrt::com_ptr<ID3D11Texture2D>, winrt::com_ptr<ID3D12Resource>>;
	using Fence = std::variant<std::monostate, winrt::com_ptr<ID3D11Fence>, winrt::com_ptr<ID3D12Fence>>;

	// One exact-frame native guide set. All resources are in COMMON after the
	// submitted producer fence; their lifetime is owned by Output's frame lease.
	enum class UpscaleInput : uint8_t { Color, Depth, Motion, Reactive, Composition, Count };
	inline constexpr size_t kUpscaleInputCount = static_cast<size_t>(UpscaleInput::Count);
	struct UpscaleInputs
	{
		std::array<winrt::com_ptr<ID3D12Resource>, kUpscaleInputCount> resources;
		winrt::com_ptr<ID3D12Fence> ready;
		bool resetHistory = true, eyeAdapted = false;
		TemporalParameters temporal;
	};

	struct Output
	{
		Semantic semantic = Semantic::SceneColor;
		Composition composition = Composition::Replace;
		FrameIdentity identity;
		Extent extent;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		Resource resource;
		Fence fence;
		uint64_t fenceValue = 0;
		// Producer lease protects allocation reuse; producer still retires its own in-flight GPU work.
		std::shared_ptr<const void> lifetime;
		uint64_t cameraRevision = 0;
		bool diagnosticOnly = false;
		std::optional<UpscaleInputs> upscale;
		// Color is available on DX12 even for clear-only diagnostic frames.
		winrt::com_ptr<ID3D12Resource> nativeColor;
		winrt::com_ptr<ID3D12Fence> nativeReady;
		// Shared producer-owned completion fence for DX11 GPU consumption.
		winrt::com_ptr<ID3D11Fence> consumerFence11;
		winrt::com_ptr<ID3D12Fence> consumerFence12;
		uint64_t consumerFenceValue = 0;
	};

	struct Statistics
	{
		FrameIdentity identity;
		Extent extent;
		bool resourcesReady = false;
		bool loading = false;
		bool stopped = false;
		uint64_t executions = 0;
		uint64_t skipped = 0;
		uint64_t duplicateBoundaries = 0;
		uint64_t invalidated = 0;
		uint32_t readyOutputs = 0;
		uint32_t pendingOutputs = 0;
		DXGI_FORMAT colorFormat = DXGI_FORMAT_UNKNOWN;
		uint64_t consumedOutputs = 0, interopCopies = 0, interopLogicalBytes = 0, gpuWaits = 0, signalFailures = 0;
	};

	class Composite
	{
	public:
		BaselineEffects effects;

		/** @brief Consumes compatible diagnostic color before upscaling and frame-generation input capture. */
		bool Execute(uint64_t cameraRevision = 0, bool allowDiagnostic = false, bool preferNativeUpscale = false, bool captureFrameGeneration = false);
		// Refresh the resource epoch before camera-dependent producers publish.
		uint64_t PrepareFrame(FrameContext context, bool refresh = false);
		bool NeedsFrame(FrameIdentity identity) const;
		// Transfer the exact accepted frame to the existing runtime FSR dispatch.
		std::optional<Output> TakeUpscaleFrame(uint32_t frame);
		// Independently leased exact-frame guides for frame generation, even without FSR.
		std::optional<Output> TakeFrameGenerationFrame(uint32_t frame);
		/** @brief Dispatch native runtime FSR into the retained post-processing target. */
		bool RunRuntimeUpscaling(bool compatibility);
		// Main/loading menus have no world camera. Keep their compatibility route
		// separate from the mandatory DXR image path.
		bool SetCompatibility(bool active);

		/** @brief Rejects stale output after resource creation or recreation. */
		void Invalidate();

		/** @brief Suspends output acceptance across loading transitions. */
		void SetLoading(bool opening);

		/** @brief Stops execution and releases publication references without waiting on the GPU. */
		void Shutdown();

		/** @brief Thread-safe snapshot for future producers and diagnostics. */
		Statistics GetStatistics() const;

		/** @brief Offers a producer-owned resource for its exact frame and NC generation. */
		bool Publish(Output output);

	private:
		struct TextureIdentity
		{
			uintptr_t address = 0;
			Extent extent;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			bool operator==(const TextureIdentity&) const = default;
		};

		struct EngineInputs
		{
			TextureIdentity color;
			Extent extent;
			bool operator==(const EngineInputs&) const = default;
		};

		static TextureIdentity Describe(ID3D11Texture2D* texture);
		static std::optional<EngineInputs> ReadEngineInputs();
		void InvalidateLocked();
		bool RefreshInputsLocked();
		void AcquireOutputs(FrameIdentity identity, uint64_t cameraRevision, bool allowDiagnostic, bool preferNativeUpscale, bool captureFrameGeneration);
		bool ConsumeDiagnostic(Output& output, bool count = true);

		mutable std::mutex mutex;
		FrameTracker tracker;
		std::optional<EngineInputs> engineInputs;
		std::optional<FrameContext> frameContext;
		std::optional<uint32_t> preparedFrame;
		std::array<std::optional<Output>, static_cast<size_t>(Semantic::Count)> outputs;
		std::optional<Output> upscaleFrame;
		std::optional<Output> frameGenerationFrame;
		bool compatibility = false;
		Statistics stats{ .identity = { 0, 1 } };
	};
}

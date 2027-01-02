#pragma once

#include "../../../package/Shaders/Common/NativeTraversal.hlsli"
#include "NativeResourceUpload.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <array>
#include <directx/d3dx12.h>

namespace DX12Native
{
#ifdef TRACY_ENABLE
	/** @brief Report hardware queries separately from logical lighting samples. */
	inline void PlotTraversals(const uint32_t* values, bool indirect)
	{
		const auto total = [&](uint32_t firstIndex, uint32_t lastIndex) {
			int64_t count = 0;
			for (uint32_t i = firstIndex; i <= lastIndex; ++i)
				count += values[i];
			return count;
		};
		const int64_t launched = total(kStaticHitLaunch, kFixtureLaunch);
		const int64_t rejected = total(kFixtureRejected, kTintRejected);
		if (indirect) {
			TracyPlot("DX12.Illumination.Traversals", launched);
			TracyPlot("DX12.Illumination.Skipped", rejected);
			TracyPlot("DX12.Illumination.StaticHitsTraced", int64_t(values[kStaticHitLaunch]));
			TracyPlot("DX12.Illumination.MovingHitsTraced", int64_t(values[kMovingHitLaunch]));
			TracyPlot("DX12.Illumination.StaticShadowTraces", int64_t(values[kStaticShadowLaunch]));
			TracyPlot("DX12.Illumination.MovingShadowTraces", int64_t(values[kMovingShadowLaunch]));
			TracyPlot("DX12.Illumination.StaticGlassTraces", int64_t(values[kStaticGlassLaunch]));
			TracyPlot("DX12.Illumination.MovingGlassTraces", int64_t(values[kMovingGlassLaunch]));
			TracyPlot("DX12.Illumination.ReceiverBoundsSkips", int64_t(values[kReceiverRejected]));
			TracyPlot("DX12.Illumination.CasterBoundsSkips", int64_t(values[kCasterRejected]));
			TracyPlot("DX12.Illumination.StaticGlassSkips", int64_t(values[kStaticGlassRejected]));
			TracyPlot("DX12.Illumination.MovingGlassSkips", int64_t(values[kMovingGlassRejected]));
			TracyPlot("DX12.Illumination.ZeroTintSkips", int64_t(values[kTintRejected]));
		} else {
			TracyPlot("DX12.Direct.Traversals", launched);
			TracyPlot("DX12.Direct.Skipped", rejected);
			TracyPlot("DX12.Direct.StaticShadowTraces", int64_t(values[kStaticShadowLaunch]));
			TracyPlot("DX12.Direct.MovingShadowTraces", int64_t(values[kMovingShadowLaunch]));
			TracyPlot("DX12.Direct.StaticGlassTraces", int64_t(values[kStaticGlassLaunch]));
			TracyPlot("DX12.Direct.MovingGlassTraces", int64_t(values[kMovingGlassLaunch]));
			TracyPlot("DX12.Direct.FixtureTraces", int64_t(values[kFixtureLaunch]));
			TracyPlot("DX12.Direct.EnclosureSkips", int64_t(values[kFixtureRejected]));
			TracyPlot("DX12.Direct.CasterBoundsSkips", int64_t(values[kCasterRejected]));
			TracyPlot("DX12.Direct.StaticGlassSkips", int64_t(values[kStaticGlassRejected]));
			TracyPlot("DX12.Direct.MovingGlassSkips", int64_t(values[kMovingGlassRejected]));
			TracyPlot("DX12.Direct.ContactSkips", int64_t(values[kContactRejected]));
			TracyPlot("DX12.Direct.LampVisibilityReuses", int64_t(values[kLampReuse]));
			TracyPlot("DX12.Direct.RejectedTaps", int64_t(values[kDirectTapRejected]));
			TracyPlot("DX12.Direct.EmptyGroups", int64_t(values[kEmptyDirectTile]));
			TracyPlot("DX12.Direct.ZeroTintSkips", int64_t(values[kTintRejected]));
		}
	}
#endif

	/** @brief One UAV per in-flight submission. Read only once its queue fence has retired. */
	struct TraversalTelemetry
	{
		static constexpr UINT kBytes = kTraversalCount * sizeof(uint32_t);

		[[nodiscard]] static bool Capturing()
		{
#if defined(TRACY_ENABLE) && defined(TRACY_ON_DEMAND)
			return TracyIsConnected;
#elif defined(TRACY_ENABLE)
			return true;
#else
			return false;
#endif
		}

		bool enabled = false, unavailable = false;
		winrt::com_ptr<ID3D12Resource> counters;
#ifdef TRACY_ENABLE
		winrt::com_ptr<ID3D12Resource> zero, readback;
		bool pending = false;
#endif

		/** @brief Snapshot the profiler state once so the shader and both copies agree. */
		bool Select(ID3D12Device* device, bool available)
		{
			enabled = available && !unavailable && Capturing();
			if (enabled && !counters) {
				Prepare(device);
				enabled = bool(counters);
			}
			return enabled;
		}

		void Prepare([[maybe_unused]] ID3D12Device* device)
		{
#ifdef TRACY_ENABLE
			try {
				zero = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(kBytes),
					D3D12_RESOURCE_STATE_GENERIC_READ, L"DX12NativeScene::TraversalReset");
				const std::array<uint32_t, kTraversalCount> empty{};
				Util::WriteNativeUpload(zero.get(), empty.data(), kBytes);
				readback = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_READBACK, CD3DX12_RESOURCE_DESC::Buffer(kBytes),
					D3D12_RESOURCE_STATE_COPY_DEST, L"DX12NativeScene::TraversalReadback");
				counters = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
					CD3DX12_RESOURCE_DESC::Buffer(kBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
					D3D12_RESOURCE_STATE_COPY_DEST, L"DX12NativeScene::TraversalCounters");
			} catch (...) {
				zero = nullptr;
				readback = nullptr;
				unavailable = true;
				logger::warn("DX12 traversal counters unavailable until this submission slot is recreated");
			}
#endif
		}

		void Bind(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE handle) const
		{
			D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			view.Buffer.NumElements = kTraversalCount;
			view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
			device->CreateUnorderedAccessView(enabled ? counters.get() : nullptr, nullptr, &view, handle);
		}

		void Begin([[maybe_unused]] ID3D12GraphicsCommandList* list) const
		{
#ifdef TRACY_ENABLE
			if (!enabled)
				return;
			list->CopyBufferRegion(counters.get(), 0, zero.get(), 0, kBytes);
			const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(counters.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			list->ResourceBarrier(1, &barrier);
#endif
		}

		void Finish([[maybe_unused]] ID3D12GraphicsCommandList* list)
		{
#ifdef TRACY_ENABLE
			if (!enabled)
				return;
			auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(counters.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->ResourceBarrier(1, &barrier);
			list->CopyBufferRegion(readback.get(), 0, counters.get(), 0, kBytes);
			barrier = CD3DX12_RESOURCE_BARRIER::Transition(counters.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
			list->ResourceBarrier(1, &barrier);
#endif
		}

#ifdef TRACY_ENABLE
		void Submitted() { pending = enabled; }

		void Collect(bool primary)
		{
			if (!pending)
				return;
			const auto started = Util::GetQpcTicks();
			pending = false;
			const D3D12_RANGE read{ 0, kBytes };
			void* data = nullptr;
			if (FAILED(readback->Map(0, &read, &data)))
				return;
			const auto* values = static_cast<const uint32_t*>(data);
			if (primary) {
				TracyPlot("DX12.Primary.StaticTraces", int64_t(values[kStaticHitLaunch]));
				TracyPlot("DX12.Primary.MovingTraces", int64_t(values[kMovingHitLaunch]));
				TracyPlot("DX12.Primary.ReceiverBoundsSkips", int64_t(values[kReceiverRejected]));
				TracyPlot("DX12.Primary.StaticShadowTraces", int64_t(values[kStaticShadowLaunch]));
				TracyPlot("DX12.Primary.MovingShadowTraces", int64_t(values[kMovingShadowLaunch]));
				TracyPlot("DX12.Primary.CasterBoundsSkips", int64_t(values[kCasterRejected]));
			} else {
				PlotTraversals(values, false);
			}
			const D3D12_RANGE none{};
			readback->Unmap(0, &none);
			const double elapsed = Util::QpcElapsedUs(started, Util::GetQpcTicks(), Util::GetQpcFrequency());
			if (primary)
				TracyPlot("DX12.Primary.CounterReadbackUs", elapsed);
			else
				TracyPlot("DX12.Direct.CounterReadbackUs", elapsed);
		}
#endif
	};
}

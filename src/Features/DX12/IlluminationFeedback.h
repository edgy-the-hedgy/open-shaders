#pragma once

#include "../../../package/Shaders/Common/IlluminationHit.hlsli"
#include "NativeResourceUpload.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <directx/d3dx12.h>
#include <span>
#include <utility>

namespace DX12Native
{
	/** @brief Fence-owned record of the instances that primary rays reached, static before moving. */
	struct IlluminationFeedback
	{
		winrt::com_ptr<ID3D12Resource> views, zero, readback;
		uint32_t staticCount = 0, count = 0;

		/** @brief Size and clear the buffers for this submission. */
		void Prepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, uint32_t stationary, uint32_t moving)
		{
			staticCount = stationary;
			count = stationary + moving;
			const uint64_t bytes = std::max(1u, count) * sizeof(HitView);
			if (!readback || readback->GetDesc().Width < bytes) {
				const auto size = std::bit_ceil(bytes);
				const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(size);
				readback = nullptr;
				views = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
					CD3DX12_RESOURCE_DESC::Buffer(size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::VisibleInstances");
				// Committed resources start zeroed and nothing writes this one.
				zero = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, buffer,
					D3D12_RESOURCE_STATE_GENERIC_READ, L"RaytracedIllumination::ResetVisibleInstances");
				readback = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_READBACK, buffer,
					D3D12_RESOURCE_STATE_COPY_DEST, L"RaytracedIllumination::VisibleInstancesReadback");
			}
			Copy(list, D3D12_RESOURCE_STATE_COPY_DEST, views.get(), zero.get());
		}

		/** @brief Copy the record after the material pass wrote it. */
		void Finish(ID3D12GraphicsCommandList* list) const { Copy(list, D3D12_RESOURCE_STATE_COPY_SOURCE, readback.get(), views.get()); }

		/** @brief Hand the record of a retired submission to the reader once. */
		template <class Reader>
		void Collect(Reader&& reader)
		{
			const auto entries = std::exchange(count, 0u);
			const D3D12_RANGE read{ 0, entries * sizeof(HitView) };
			void* data = nullptr;
			if (!entries || FAILED(readback->Map(0, &read, &data)))
				return;
			reader(std::span(static_cast<const HitView*>(data), entries));
			const D3D12_RANGE noWrite{};
			readback->Unmap(0, &noWrite);
		}

	private:
		void Copy(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state, ID3D12Resource* destination, ID3D12Resource* source) const
		{
			if (!count)
				return;
			D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(views.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, state);
			list->ResourceBarrier(1, &barrier);
			list->CopyBufferRegion(destination, 0, source, 0, count * sizeof(HitView));
			std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			list->ResourceBarrier(1, &barrier);
		}
	};
}

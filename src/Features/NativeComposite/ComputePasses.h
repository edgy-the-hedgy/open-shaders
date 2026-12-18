#pragma once

#include "../DX12/NativePipelineCache.h"
#include <directx/d3dx12.h>
#include <winrt/base.h>

namespace NativeComposite
{
	// These passes consume the finished linear world image and guides.
	// They never invoke traversal, update reconstruction history or train caches.
	class ComputePasses
	{
		winrt::com_ptr<ID3D12PipelineState> lighting, particles, meter, apply, skinHorizontal;

	public:
		static constexpr uint32_t Count = 5;

		void InitializePass(ID3D12Device* device, ID3D12RootSignature* signature, uint64_t rootHash, size_t limit, uint32_t index)
		{
			constexpr const char* files[]{ "CompositeNativeLighting.dxil", "CompositeNativeParticles.dxil",
				"MeterNativeExposure.dxil", "ApplyNativeExposure.dxil", "DiffuseNativeSkinHorizontal.dxil" };
			winrt::com_ptr<ID3D12PipelineState>* passes[]{ &lighting, &particles, &meter, &apply, &skinHorizontal };
			static_assert(std::size(files) == Count && std::size(passes) == Count);
			if (index >= Count)
				throw std::out_of_range("NativeComposite pass");
			*passes[index] = DX12Native::LoadNativeCompute(device, signature, rootHash, files[index], limit);
		}

		bool HasLighting() const { return bool(lighting); }

		void ComposeLighting(ID3D12GraphicsCommandList* commands, uint32_t width, uint32_t height, bool separable) const
		{
			const auto order = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
			commands->ResourceBarrier(1, &order);
			if (separable) {
				commands->SetPipelineState(skinHorizontal.get());
				commands->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);
				commands->ResourceBarrier(1, &order);
			}
			commands->SetPipelineState(lighting.get());
			commands->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);
		}

		bool HasParticles() const { return bool(particles); }
		bool HasExposure() const { return meter && apply; }

		void Record(ID3D12GraphicsCommandList* commands, uint32_t width, uint32_t height,
			bool drawParticles, bool adapt, bool alreadyMetered) const
		{
			const auto dispatch = [&](ID3D12PipelineState* pass, bool singleGroup) {
				const auto order = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
				commands->ResourceBarrier(1, &order);
				commands->SetPipelineState(pass);
				commands->Dispatch(singleGroup ? 1u : (width + 7u) / 8u, singleGroup ? 1u : (height + 7u) / 8u, 1u);
			};
			if (drawParticles && HasParticles())
				dispatch(particles.get(), false);
			if (adapt && HasExposure()) {
				if (!alreadyMetered)
					dispatch(meter.get(), true);
				dispatch(apply.get(), false);
			}
		}
	};
}

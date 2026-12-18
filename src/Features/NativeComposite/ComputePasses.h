#pragma once

#include "Utils/FileSystem.h"
#include <directx/d3dx12.h>
#include <winrt/base.h>

namespace NativeComposite
{
	// These passes consume the finished linear world image and guides.
	// They never invoke traversal, update reconstruction history or train caches.
	class ComputePasses
	{
		winrt::com_ptr<ID3D12PipelineState> lighting, particles, meter, apply;

	public:
		void Initialize(ID3D12Device* device, ID3D12RootSignature* signature, size_t limit)
		{
			const auto load = [&](const char* name, auto& destination) {
				try {
					const auto code = Util::FileHelpers::ReadBoundedBinary(
						Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / name, limit);
					D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
					desc.pRootSignature = signature;
					desc.CS = { code.data(), code.size() };
					DX::ThrowIfFailed(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(destination.put())));
				} catch (const std::exception& e) {
					logger::warn("[NativeComposite] {} unavailable: {}", name, e.what());
				}
			};
			load("CompositeNativeLighting.dxil", lighting);
			load("CompositeNativeParticles.dxil", particles);
			load("MeterNativeExposure.dxil", meter);
			load("ApplyNativeExposure.dxil", apply);
		}

		bool HasLighting() const { return bool(lighting); }

		void ComposeLighting(ID3D12GraphicsCommandList* commands, uint32_t width, uint32_t height) const
		{
			const auto order = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
			commands->ResourceBarrier(1, &order);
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

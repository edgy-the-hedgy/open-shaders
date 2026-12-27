#pragma once

#include <cstdint>
#include <d3d12.h>
#include <winrt/base.h>

namespace DX12Native
{
	/** @brief Lazy DXR state and shader table retained by the illumination pass until GPU retirement. */
	class IlluminationPipeline
	{
	public:
		/** @brief Trace secondary rays with the caller's bound root arguments. False permits a RayQuery fallback. */
		bool Dispatch(ID3D12Device* device, ID3D12RootSignature* root, ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height);

	private:
		void Initialize(ID3D12Device* device, ID3D12RootSignature* root);

		winrt::com_ptr<ID3D12StateObject> state;
		winrt::com_ptr<ID3D12Resource> table;
		bool unavailable = false;
	};
}

#pragma once

#include <cstdint>
#include <d3d12.h>
#include <memory>

namespace DX12Native
{
	/** @brief Signals/checker bits: 1 GI, 2 unified reflections. Trace when (x+y+frame) is even. */
	struct IlluminationRRInputs
	{
		ID3D12Resource* receivers;  // Seven layers, NON_PIXEL_SHADER_RESOURCE.
		ID3D12Resource *diffuse, *specular;  // UAV, with receiver class and coverage in alpha.
		ID3D12Resource* distances;  // UAV with signed GI/reflection ray lengths in xy. A miss is -1.
		uint32_t frame, scope, signals, checker;
		bool reset, waterReflections;
	};

	/** @brief Owns histories for one immutable set of illumination targets. */
	class IlluminationRegeneration
	{
	public:
		/** @brief Preserve raw signals on failure and return the regenerated bit mask. Retain the submission through its GPU fence. */
		uint32_t Record(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
			const IlluminationRRInputs& inputs, std::shared_ptr<void>& retain) noexcept;

	private:
		struct State;
		std::shared_ptr<State> active;
	};
}

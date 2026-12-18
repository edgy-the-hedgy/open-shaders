#pragma once

#include <cstdint>
#include <d3d12.h>
#include <winrt/base.h>

namespace DX12Native
{
	// ShaderCache owns ordering, cancellation and the worker budget. The
	// render thread snapshots the device before the first task is submitted.
	uint32_t StartupPipelineTaskCount();
	bool PrepareStartupPipeline(uint32_t index, uint64_t generation);
	void InvalidateStartupPipelines(uint64_t generation);

	struct SkinningPipeline
	{
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> state;
	};
	SkinningPipeline AcquireNativeSkinning(ID3D12Device* device);
}

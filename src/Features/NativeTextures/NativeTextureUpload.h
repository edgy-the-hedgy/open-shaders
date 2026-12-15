#pragma once

#include "NativeTextures.h"
#include <DirectXTex.h>

namespace NativeTextures
{
	// One bounded original DDS upload; no decoded CPU image survives submission.
	struct TextureUpload
	{
		std::shared_ptr<ResidentTexture> texture;
		winrt::com_ptr<ID3D12Resource> staging;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		winrt::com_ptr<ID3D12CommandQueue> queue;
		winrt::com_ptr<ID3D12Fence> fence;
		uint64_t stagingBytes = 0, readyValue = 0;
	};

	bool NormalFormatEligible(DXGI_FORMAT format);
	bool NormalSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes);
	bool MaterialSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes);
	bool DiffuseSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes);
	std::shared_ptr<TextureUpload> UploadOriginalTexture(ID3D12Device* device, ID3D12CommandQueue* queue,
		const std::string& path, const DirectX::TexMetadata& expected, bool& deferred);
}

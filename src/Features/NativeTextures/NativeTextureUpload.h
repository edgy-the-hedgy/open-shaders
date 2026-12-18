#pragma once

#include "NativeTextures.h"
#include "Features/DX12/VideoMemoryBudget.h"
#include <DirectXTex.h>

namespace NativeTextures
{
	// A single read/decode window per catalog. Only encoded bytes and image
	// storage cross the worker boundary, never an open BSResource stream.
	struct TextureSource
	{
		std::string path;
		DirectX::TexMetadata metadata{};
		uint64_t bytes = 0;
		std::vector<uint8_t> encoded;
		DirectX::ScratchImage image;
		bool decoded = false, submitted = false;
	};

	// Each slot owns one reusable upload heap, allocator and command list.
	// Reuse starts only after the batch's completion fence has retired.
	struct TextureUpload
	{
		std::vector<std::shared_ptr<ResidentTexture>> textures;
		winrt::com_ptr<ID3D12Resource> staging;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		winrt::com_ptr<ID3D12CommandQueue> queue;
		winrt::com_ptr<ID3D12Fence> fence;
		uint64_t stagingBytes = 0, readyValue = 0, sequence = 0, textureBytes = 0, sourceBytes = 0;

		void ReleaseStaging()
		{
			staging = nullptr;
			stagingBytes = 0;
		}
	};

	bool NormalFormatEligible(DXGI_FORMAT format);
	bool NormalSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes);
	bool MaterialSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes);
	bool DiffuseSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes);
	bool ReadOriginalTexture(TextureSource& source);
	bool DecodeOriginalTexture(TextureSource& source);
	enum class UploadResult { Submitted, Invalid, Busy, Budget };
	UploadResult UploadOriginalTextures(ID3D12Device* device, ID3D12CommandQueue* queue,
		std::span<TextureSource> sources, TextureUpload& batch, DX12Native::VideoMemoryBudget& budget, uint64_t otherStagingBytes);
}

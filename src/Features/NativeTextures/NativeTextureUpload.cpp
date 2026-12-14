#include "NativeTextureUpload.h"

#include "TextureSourcePolicy.h"
#include "Features/DX12/VideoMemoryBudget.h"
#include "Features/DX12/DX12GpuRetirement.h"
#include "RE/B/BSResourceNiBinaryStream.h"
#include "Utils/TracyZones.h"

#include <directx/d3dx12.h>
#include <cstring>
#include <vector>

namespace NativeTextures
{
	namespace
	{
		constexpr uint64_t kMaxSourceBytes = 128 * DX12Native::VideoMemoryBudget::kMiB;
		constexpr uint64_t kMaxStagingBytes = 128 * DX12Native::VideoMemoryBudget::kMiB;
	}
	bool NormalFormatEligible(DXGI_FORMAT format)
	{
		// All these formats have ordinary unsigned RGBA sampling semantics.
		// BC5, signed, typeless, sRGB, cube and non-RGBA encodings are excluded.
		switch (format) {
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC7_UNORM:
			return true;
		default:
			return false;
		}
	}

	static bool SourceDimensionsEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes)
	{
		return sourceBytes && sourceBytes <= kMaxSourceBytes &&
			NormalMetadataEligible(metadata.dimension == DirectX::TEX_DIMENSION_TEXTURE2D, metadata.IsCubemap(),
				metadata.arraySize, metadata.width, metadata.height, metadata.mipLevels) &&
			metadata.width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
			metadata.height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && metadata.mipLevels <= D3D12_REQ_MIP_LEVELS;
	}

	bool NormalSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes)
	{
		return SourceDimensionsEligible(metadata, sourceBytes) && NormalFormatEligible(metadata.format);
	}

	bool DiffuseSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes)
	{
		if (!SourceDimensionsEligible(metadata, sourceBytes))
			return false;
		switch (DirectX::MakeLinear(metadata.format)) {
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
			return true;
		default:
			return false;
		}
	}

	std::shared_ptr<TextureUpload> UploadOriginalTexture(ID3D12Device* device, ID3D12CommandQueue* queue,
		const std::string& path, const DirectX::TexMetadata& expected, bool& deferred)
	{
		ZoneScopedN("NativeTextures::UploadOriginal");
		deferred = false;
		if (!device || !queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
			!DiffuseSourceEligible(expected, 1) || DX12Native::GpuDeviceRemoved(device))
			return {};

		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ expected.format };
		if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
			!(support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) || !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE))
			return {};
		const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DirectX::MakeTypeless(expected.format), expected.width,
			uint32_t(expected.height), 1, uint16_t(expected.mipLevels));
		const uint32_t count = uint32_t(expected.mipLevels);
		std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
		std::vector<UINT> rows(count);
		std::vector<UINT64> rowBytes(count);
		uint64_t stagingSize = 0;
		device->GetCopyableFootprints(&desc, 0, count, 0, footprints.data(), rows.data(), rowBytes.data(), &stagingSize);
		if (!stagingSize || stagingSize > kMaxStagingBytes)
			return {};
		const auto stagingDesc = CD3DX12_RESOURCE_DESC::Buffer(stagingSize);
		const auto textureBytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
		const auto stagingBytes = device->GetResourceAllocationInfo(0, 1, &stagingDesc).SizeInBytes;
		if (!textureBytes || textureBytes == UINT64_MAX || !stagingBytes || stagingBytes == UINT64_MAX)
			return {};
		const auto fits = [&] {
			const auto available = DX12Native::VideoMemoryBudget{}.Query(device, 0).effectiveBytes;
			return textureBytes <= available && stagingBytes <= available - textureBytes;
		};
		if (!fits()) {
			deferred = true;
			return {};
		}

		// Engine resource resolution follows the actual loose-file/BSA override order.
		RE::BSResourceNiBinaryStream stream(path);
		if (!stream.good() || !stream.stream || !stream.stream->totalSize || stream.stream->totalSize > kMaxSourceBytes)
			return {};
		std::vector<uint8_t> bytes(size_t(stream.stream->totalSize));
		if (!stream.read(bytes.data(), uint32_t(bytes.size())))
			return {};
		DirectX::ScratchImage image;
		if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NO_LEGACY_EXPANSION, nullptr, image)))
			return {};
		const auto& loaded = image.GetMetadata();
		if (loaded.format != expected.format || loaded.width != expected.width || loaded.height != expected.height ||
			loaded.mipLevels != expected.mipLevels || loaded.arraySize != 1 || loaded.IsCubemap())
			return {};
		for (uint32_t mip = 0; mip < count; ++mip) {
			const auto* sub = image.GetImage(mip, 0, 0);
			if (!sub || sub->rowPitch < rowBytes[mip] || sub->slicePitch < sub->rowPitch * rows[mip])
				return {};
		}
		if (!fits()) {
			deferred = true;
			return {};
		}

		auto batch = std::make_shared<TextureUpload>();
		batch->texture = std::make_shared<ResidentTexture>();
		auto& texture = *batch->texture;
		texture.path = path;
		texture.format = expected.format;
		texture.width = uint32_t(expected.width);
		texture.height = uint32_t(expected.height);
		texture.mips = count;
		texture.allocationBytes = textureBytes;
		batch->stagingBytes = stagingBytes;
		batch->queue.copy_from(queue);
		const auto defaultHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
		const auto uploadHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
		DX::ThrowIfFailed(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(texture.resource.put())));
		DX::ThrowIfFailed(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &stagingDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(batch->staging.put())));
		void* mapped = nullptr;
		const D3D12_RANGE noRead{};
		DX::ThrowIfFailed(batch->staging->Map(0, &noRead, &mapped));
		for (uint32_t mip = 0; mip < count; ++mip) {
			const auto* sub = image.GetImage(mip, 0, 0);
			const auto& footprint = footprints[mip];
			for (uint32_t row = 0; row < rows[mip]; ++row)
				std::memcpy(static_cast<uint8_t*>(mapped) + size_t(footprint.Offset) + size_t(row) * footprint.Footprint.RowPitch,
					sub->pixels + size_t(row) * sub->rowPitch, size_t(rowBytes[mip]));
		}
		batch->staging->Unmap(0, nullptr);
		image.Release();
		std::vector<uint8_t>().swap(bytes);

		const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(texture.descriptor.put())));
		D3D12_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = texture.format;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Texture2D.MipLevels = count;
		device->CreateShaderResourceView(texture.resource.get(), &view, texture.descriptor->GetCPUDescriptorHandleForHeapStart());

		DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(batch->allocator.put())));
		DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, batch->allocator.get(), nullptr,
			IID_PPV_ARGS(batch->commands.put())));
		DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(batch->fence.put())));
		for (uint32_t mip = 0; mip < count; ++mip) {
			const CD3DX12_TEXTURE_COPY_LOCATION destination(texture.resource.get(), mip);
			const CD3DX12_TEXTURE_COPY_LOCATION source(batch->staging.get(), footprints[mip]);
			batch->commands->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
		}
		const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(texture.resource.get(),
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		batch->commands->ResourceBarrier(1, &barrier);
		DX::ThrowIfFailed(batch->commands->Close());
		ID3D12CommandList* lists[]{ batch->commands.get() };
		queue->ExecuteCommandLists(1, lists);
		batch->readyValue = SUCCEEDED(queue->Signal(batch->fence.get(), 1)) ? 1 : UINT64_MAX;
		return batch;
	}
}

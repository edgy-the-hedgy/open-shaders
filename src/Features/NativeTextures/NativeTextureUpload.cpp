#include "NativeTextureUpload.h"

#include "TextureSourcePolicy.h"
#include "Features/DX12/VideoMemoryBudget.h"
#include "Features/DX12/DX12GpuRetirement.h"
#include "Features/DX12/NativeResourceUpload.h"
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

	static bool SourceDimensionsEligible(const DirectX::TexMetadata& metadata)
	{
		return
			NormalMetadataEligible(metadata.dimension == DirectX::TEX_DIMENSION_TEXTURE2D, metadata.IsCubemap(),
				metadata.arraySize, metadata.width, metadata.height, metadata.mipLevels) &&
			metadata.width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
			metadata.height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && metadata.mipLevels <= D3D12_REQ_MIP_LEVELS;
	}

	static bool SourceLayoutEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes)
	{
		return SourceDimensionsEligible(metadata) &&
			DDSMipChainFits(metadata.width, metadata.height, metadata.mipLevels, sourceBytes,
				kMaxSourceBytes, kMaxStagingBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,
				[format = metadata.format](uint64_t width, uint64_t height) {
					size_t row = 0, slice = 0;
					if (FAILED(DirectX::ComputePitch(format, size_t(width), size_t(height), row, slice)))
						return std::pair<uint64_t, uint64_t>{};
					return std::pair<uint64_t, uint64_t>{ row, slice };
				});
	}

	bool NormalSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes)
	{
		return NormalFormatEligible(metadata.format) && SourceLayoutEligible(metadata, sourceBytes);
	}

	static bool DiffuseFormatEligible(DXGI_FORMAT format)
	{
		switch (DirectX::MakeLinear(format)) {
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

	bool DiffuseSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes)
	{
		return DiffuseFormatEligible(metadata.format) && SourceLayoutEligible(metadata, sourceBytes);
	}

	static bool MaterialFormatEligible(DXGI_FORMAT format)
	{
		if (DiffuseFormatEligible(format) || NormalFormatEligible(format))
			return true;
		switch (format) {
		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC4_SNORM:
		case DXGI_FORMAT_BC5_SNORM:
		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R8_SNORM:
		case DXGI_FORMAT_R8G8_SNORM:
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16_SNORM:
		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_BC6H_UF16:
		case DXGI_FORMAT_BC6H_SF16:
			return true;
		default:
			return false;
		}
	}

	bool MaterialSourceEligible(const DirectX::TexMetadata& metadata, uint64_t sourceBytes)
	{
		if (!MaterialFormatEligible(metadata.format) || sourceBytes > kMaxSourceBytes)
			return false;
		if (!metadata.IsCubemap())
			return SourceLayoutEligible(metadata, sourceBytes);
		// Single cube: six complete 2D mip chains, each with conservative staging allowance.
		if (metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || metadata.arraySize != 6 ||
			metadata.width != metadata.height || sourceBytes < kDDSMinimumHeaderBytes)
			return false;
		auto face = metadata;
		face.arraySize = 1;
		face.miscFlags &= ~DirectX::TEX_MISC_TEXTURECUBE;
		const auto faceBytes = (sourceBytes - kDDSMinimumHeaderBytes) / 6u + kDDSMinimumHeaderBytes;
		return SourceDimensionsEligible(face) && DDSMipChainFits(face.width, face.height, face.mipLevels,
			faceBytes, kMaxSourceBytes, kMaxStagingBytes / 6u - D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,
			D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,
			[format = face.format](uint64_t width, uint64_t height) {
				size_t row = 0, slice = 0;
				if (FAILED(DirectX::ComputePitch(format, size_t(width), size_t(height), row, slice)))
					return std::pair<uint64_t, uint64_t>{};
				return std::pair<uint64_t, uint64_t>{ row, slice };
			});
	}

	bool ReadOriginalTexture(TextureSource& source)
	{
		ZoneScopedN("NativeTextures::ReadDDS");
		RE::BSResourceNiBinaryStream stream(source.path);
		if (!stream.good() || !stream.stream || stream.stream->totalSize != source.bytes ||
			!MaterialSourceEligible(source.metadata, source.bytes))
			return false;
		source.encoded.resize(size_t(source.bytes));
		return !!stream.read(source.encoded.data(), uint32_t(source.bytes));
	}

	static bool Matches(const DirectX::TexMetadata& a, const DirectX::TexMetadata& b)
	{
		return a.format == b.format && a.width == b.width && a.height == b.height &&
			a.mipLevels == b.mipLevels && a.arraySize == b.arraySize && a.dimension == b.dimension &&
			a.IsCubemap() == b.IsCubemap() && a.depth == b.depth;
	}

	bool DecodeOriginalTexture(TextureSource& source)
	{
		ZoneScopedN("NativeTextures::DecodeDDS");
		const auto bytes = std::move(source.encoded);
		if (bytes.size() != source.bytes)
			return false;
		// A loose file can change after the initial header observation. Validate
		// the resident payload before allowing DirectXTex to allocate its image.
		DirectX::TexMetadata current{};
		constexpr auto flags = DirectX::DDS_FLAGS_NO_LEGACY_EXPANSION;
		if (FAILED(DirectX::GetMetadataFromDDSMemory(bytes.data(), bytes.size(), flags, current)) ||
			!Matches(current, source.metadata) || !MaterialSourceEligible(current, source.bytes))
			return false;
		return SUCCEEDED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), flags, nullptr, source.image)) &&
			Matches(source.image.GetMetadata(), current);
	}

	namespace
	{
		struct Transfer
		{
			TextureSource* source = nullptr;
			D3D12_RESOURCE_DESC desc{};
			uint64_t allocation = 0;
			std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
			std::vector<UINT> rows;
			std::vector<UINT64> rowBytes;
		};

		bool Layout(ID3D12Device* device, Transfer& item, uint64_t& end)
		{
			const auto& meta = item.source->metadata;
			D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ meta.format };
			if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
				!(support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) || !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE))
				return false;
			item.desc = CD3DX12_RESOURCE_DESC::Tex2D(DirectX::MakeTypeless(meta.format), meta.width,
				uint32_t(meta.height), uint16_t(meta.arraySize), uint16_t(meta.mipLevels));
			item.allocation = device->GetResourceAllocationInfo(0, 1, &item.desc).SizeInBytes;
			if (!item.allocation || item.allocation == UINT64_MAX)
				return false;

			const auto count = uint32_t(meta.mipLevels * meta.arraySize);
			item.footprints.resize(count);
			item.rows.resize(count);
			item.rowBytes.resize(count);
			uint64_t bytes = 0;
			device->GetCopyableFootprints(&item.desc, 0, count, 0, item.footprints.data(), item.rows.data(), item.rowBytes.data(), &bytes);
			if (!bytes || bytes > kMaxStagingBytes)
				return false;
			constexpr uint64_t mask = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1u;
			const uint64_t start = (end + mask) & ~mask;
			for (size_t i = 0; i < count; ++i) {
				const auto* sub = item.source->image.GetImage(i % meta.mipLevels, i / meta.mipLevels, 0);
				if (!sub || sub->rowPitch < item.rowBytes[i] || sub->slicePitch < sub->rowPitch * item.rows[i])
					return false;
				item.footprints[i].Offset += start;
			}
			end = start + bytes;
			return true;
		}

		void StageTexture(ID3D12Device* device, Util::NativeUploadMapping& mapped, TextureUpload& batch, Transfer& item)
		{
			auto& source = *item.source;
			const auto& meta = source.metadata;
			auto& texture = *batch.textures.emplace_back(std::make_shared<ResidentTexture>());
			texture.path = source.path;
			texture.format = meta.format;
			texture.alphaMode = static_cast<uint32_t>(source.image.GetMetadata().GetAlphaMode());
			texture.width = uint32_t(meta.width);
			texture.height = uint32_t(meta.height);
			texture.mips = uint32_t(meta.mipLevels);
			texture.arraySize = uint32_t(meta.arraySize);
			texture.cube = meta.IsCubemap();
			texture.allocationBytes = item.allocation;
			texture.resource = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, item.desc, D3D12_RESOURCE_STATE_COPY_DEST, L"NativeTextures::OriginalDDS");
			for (size_t i = 0; i < item.footprints.size(); ++i) {
				const auto* sub = source.image.GetImage(i % meta.mipLevels, i / meta.mipLevels, 0);
				const auto& footprint = item.footprints[i];
				for (uint32_t row = 0; row < item.rows[i]; ++row)
					mapped.Write(size_t(footprint.Offset) + size_t(row) * footprint.Footprint.RowPitch,
						sub->pixels + size_t(row) * sub->rowPitch, size_t(item.rowBytes[i]));
			}
			source.image.Release();
			const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(texture.descriptor.put())));
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = texture.format;
			view.ViewDimension = texture.cube ? D3D12_SRV_DIMENSION_TEXTURECUBE : D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			if (texture.cube)
				view.TextureCube.MipLevels = texture.mips;
			else
				view.Texture2D.MipLevels = texture.mips;
			device->CreateShaderResourceView(texture.resource.get(), &view, texture.descriptor->GetCPUDescriptorHandleForHeapStart());
			batch.sourceBytes += source.bytes;
		}
	}

	UploadResult UploadOriginalTextures(ID3D12Device* device, ID3D12CommandQueue* queue,
		std::span<TextureSource> sources, TextureUpload& batch, DX12Native::VideoMemoryBudget& budget, uint64_t otherStagingBytes)
	{
		ZoneScopedN("NativeTextures::SubmitBatch");
		if (!device || !queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
			batch.readyValue || DX12Native::GpuDeviceRemoved(device))
			return UploadResult::Invalid;
		std::vector<Transfer> items;
		uint64_t bytes = 0, allocation = 0;
		for (auto& source : sources) {
			if (!source.decoded)
				continue;
			auto& item = items.emplace_back();
			item.source = &source;
			if (!Layout(device, item, bytes)) {
				items.pop_back();
				continue;
			}
			allocation += item.allocation;
		}
		if (items.empty())
			return UploadResult::Invalid;
		if (bytes > kMaxStagingBytes)
			return UploadResult::Budget;
		const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
		const auto size = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
		if (!size || size > kMaxStagingBytes)
			return UploadResult::Invalid;
		if (otherStagingBytes > kMaxStagingBytes - size)
			return UploadResult::Busy;
		if (batch.staging && batch.staging->GetDesc().Width < bytes)
			batch.ReleaseStaging();
		// DXGI usage already includes in-flight batches and reusable staging.
		const auto available = budget.Query(device, 0).effectiveBytes;
		if (allocation > available || (!batch.staging && size > available - allocation))
			return UploadResult::Budget;
		if (!batch.staging) {
			batch.staging = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, desc,
				D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeTextures::DDSBatch");
			batch.stagingBytes = size;
		}

		batch.textures.clear();
		batch.textureBytes = allocation;
		batch.sourceBytes = 0;
		{
			Util::NativeUploadMapping mapped(batch.staging.get());
			for (auto& item : items)
				StageTexture(device, mapped, batch, item);
		}
		if (!batch.commands) {
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(batch.fence.put())));
			DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(batch.allocator.put())));
			DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, batch.allocator.get(), nullptr, IID_PPV_ARGS(batch.commands.put())));
		} else {
			DX::ThrowIfFailed(batch.allocator->Reset());
			DX::ThrowIfFailed(batch.commands->Reset(batch.allocator.get(), nullptr));
		}
		std::vector<D3D12_RESOURCE_BARRIER> transitions;
		transitions.reserve(items.size());
		for (size_t i = 0; i < items.size(); ++i) {
			const auto& item = items[i];
			const auto& texture = *batch.textures[i];
			for (uint32_t mip = 0; mip < item.footprints.size(); ++mip) {
				const CD3DX12_TEXTURE_COPY_LOCATION destination(texture.resource.get(), mip);
				const CD3DX12_TEXTURE_COPY_LOCATION source(batch.staging.get(), item.footprints[mip]);
				batch.commands->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
			}
			transitions.push_back(CD3DX12_RESOURCE_BARRIER::Transition(texture.resource.get(),
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
			item.source->submitted = true;
		}
		batch.commands->ResourceBarrier(UINT(transitions.size()), transitions.data());
		DX::ThrowIfFailed(batch.commands->Close());
		batch.queue.copy_from(queue);
		ID3D12CommandList* lists[]{ batch.commands.get() };
		++batch.sequence;
		batch.readyValue = UINT64_MAX;
		queue->ExecuteCommandLists(1, lists);
		if (SUCCEEDED(queue->Signal(batch.fence.get(), batch.sequence)))
			batch.readyValue = batch.sequence;
		return UploadResult::Submitted;
	}
}

#pragma once

#include "../NativeTextures/DiffuseFormat.h"
#include "../NativeTextures/TextureSourcePolicy.h"
#include "IlluminationTextures.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <cstring>
#include <span>
#include <vector>

namespace DX12
{
	/** @brief Reads the nearest small DDS mip, sampling a bounded set of rows if the chain ends early. */
	template <class ReadAt>
	bool ReadIlluminationMip(size_t length, ReadAt read, IlluminationTexture& result)
	{
		using namespace DirectX;
		constexpr size_t kSide = IlluminationTexture::kSide;
		constexpr size_t kBlockHeight = 4;
		constexpr auto kFlags = DDS_FLAGS_NO_LEGACY_EXPANSION;
		result.valid = false;
		std::array<uint8_t, NativeTextures::kDDSMaximumHeaderBytes> header{};
		size_t offset = NativeTextures::kDDSMinimumHeaderBytes;
		if (length < offset || !read(0, std::span(header).first(offset)))
			return false;
		TexMetadata meta{};
		if (FAILED(GetMetadataFromDDSMemory(header.data(), offset, kFlags, meta))) {
			if (length < header.size() || !read(offset, std::span(header).subspan(offset)) ||
				FAILED(GetMetadataFromDDSMemory(header.data(), header.size(), kFlags, meta)))
				return false;
			offset = header.size();
		}
		if (!NativeTextures::NormalMetadataEligible(meta.dimension == TEX_DIMENSION_TEXTURE2D, meta.IsCubemap(),
				meta.arraySize, meta.width, meta.height, meta.mipLevels) ||
			meta.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || meta.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
			meta.mipLevels > D3D11_REQ_MIP_LEVELS || !NativeTextures::DiffuseFormatEligible(meta.format))
			return false;

		Image source{ meta.width, meta.height, MakeLinear(meta.format), 0, 0, nullptr };
		for (size_t mip = 0; mip < meta.mipLevels; ++mip) {
			if (FAILED(ComputePitch(source.format, source.width, source.height, source.rowPitch, source.slicePitch)) ||
				source.slicePitch > length - offset)
				return false;
			if (mip + 1 == meta.mipLevels || std::max(source.width, source.height) < kSide * 2)
				break;
			offset += source.slicePitch;
			source.width = std::max(size_t{ 1 }, source.width / 2);
			source.height = std::max(size_t{ 1 }, source.height / 2);
		}

		const auto sample = [](size_t pixel, size_t extent) { return (2 * pixel + 1) * extent / (2 * kSide); };
		const size_t block = IsCompressed(source.format) ? kBlockHeight : 1;
		const size_t height = source.height;
		const bool sparse = height > kSide * block;
		if (sparse) {
			source.height = kSide * block;
			source.slicePitch = kSide * source.rowPitch;
		}
		std::vector<uint8_t> data(source.slicePitch);
		if (sparse) {
			for (size_t y = 0; y < kSide; ++y)
				if (!read(offset + sample(y, height) / block * source.rowPitch,
						std::span(data).subspan(y * source.rowPitch, source.rowPitch)))
					return false;
		} else if (!read(offset, std::span(data))) {
			return false;
		}
		source.pixels = data.data();
		ScratchImage converted;
		constexpr auto kRGBA = DXGI_FORMAT_R8G8B8A8_UNORM;
		if (source.format != kRGBA) {
			const HRESULT hr = IsCompressed(source.format) ?
			                       Decompress(source, kRGBA, converted) :
			                       Convert(source, kRGBA, TEX_FILTER_FORCE_NON_WIC, TEX_THRESHOLD_DEFAULT, converted);
			if (FAILED(hr) || !converted.GetImage(0, 0, 0))
				return false;
			source = *converted.GetImage(0, 0, 0);
		}

		XMVECTOR total = XMVectorZero();
		for (size_t y = 0; y < kSide; ++y) {
			const auto sy = sample(y, height);
			const auto* row = source.pixels + (sparse ? y * block + sy % block : sy) * source.rowPitch;
			for (size_t x = 0; x < kSide; ++x) {
				PackedVector::XMUBYTEN4 rgba;
				std::memcpy(&rgba, row + sample(x, source.width) * sizeof(rgba), sizeof(rgba));
				result.pixels[y * kSide + x] = rgba.v;
				total = XMVectorAdd(total, XMColorSRGBToRGB(PackedVector::XMLoadUByteN4(&rgba)));
			}
		}
		XMStoreFloat3(&result.average, XMVectorScale(total, 1.0f / float(result.pixels.size())));
		result.valid = true;
		return true;
	}
}

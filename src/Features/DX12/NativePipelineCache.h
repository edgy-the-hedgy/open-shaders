#pragma once

#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"

#include <array>
#include <chrono>
#include <cstring>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <winrt/base.h>

namespace DX12Native
{
	// Driver blobs are optional and local to one adapter, driver, root layout
	// and shader. A changed file replaces its old entry instead of growing
	// an unbounded directory. DXR state objects have no GetCachedBlob API.
	inline uint64_t PipelineFingerprint(const void* data, size_t length, uint64_t hash = 14695981039346656037ull)
	{
		const auto* bytes = static_cast<const unsigned char*>(data);
		for (size_t i = 0; i < length; ++i)
			hash = (hash ^ bytes[i]) * 1099511628211ull;
		return hash;
	}

	inline winrt::com_ptr<ID3D12PipelineState> LoadNativeCompute(ID3D12Device* device,
		ID3D12RootSignature* root, uint64_t rootHash, const char* name, size_t limit)
	{
		ZoneScopedN("FullNative::ComputePSO");
		ZoneText(name, std::strlen(name));
		const auto start = std::chrono::steady_clock::now();
		const auto code = Util::FileHelpers::ReadBoundedBinary(
			Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / name, limit);
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
		desc.pRootSignature = root;
		desc.CS = { code.data(), code.size() };
		constexpr size_t maxBlob = 16u * 1024u * 1024u;
		using Key = std::array<uint64_t, 5>;
		Key key{};
		std::filesystem::path path;
		std::vector<char> cached;
		winrt::com_ptr<ID3D12PipelineState> result;
		try {
			winrt::com_ptr<IDXGIFactory4> factory;
			winrt::com_ptr<IDXGIAdapter> adapter;
			LARGE_INTEGER driver{};
			DXGI_ADAPTER_DESC info{};
			const auto id = device->GetAdapterLuid();
			if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))) &&
				SUCCEEDED(factory->EnumAdapterByLuid(id, IID_PPV_ARGS(adapter.put()))) &&
				SUCCEEDED(adapter->GetDesc(&info)) &&
				SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver))) {
				key = { (uint64_t(info.VendorId) << 32) | info.DeviceId,
					(uint64_t(info.SubSysId) << 32) | info.Revision, uint64_t(driver.QuadPart),
					PipelineFingerprint(code.data(), code.size(), rootHash), 0 };
				path = Util::PathHelpers::GetCommunityShaderPath() / "DX12PipelineCache" / (std::string(name) + ".pso");
				std::error_code ec;
				if (std::filesystem::is_regular_file(path, ec)) {
					cached = Util::FileHelpers::ReadBoundedBinary(path, maxBlob + sizeof(key));
					if (cached.size() > sizeof(key)) {
						const auto* data = cached.data() + sizeof(key);
						const auto bytes = cached.size() - sizeof(key);
						key.back() = PipelineFingerprint(data, bytes);
						if (std::memcmp(cached.data(), key.data(), sizeof(key)) == 0)
							desc.CachedPSO = { data, bytes };
					}
				}
			}
		} catch (const std::exception&) {
			desc.CachedPSO = {};
		}
		const bool hit = desc.CachedPSO.CachedBlobSizeInBytes &&
			SUCCEEDED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(result.put())));
		if (!hit) {
			desc.CachedPSO = {};
			result = nullptr;
			DX::ThrowIfFailed(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(result.put())));
			if (!path.empty()) {
				try {
					winrt::com_ptr<ID3DBlob> blob;
					if (SUCCEEDED(result->GetCachedBlob(blob.put())) && blob && blob->GetBufferSize() &&
						blob->GetBufferSize() <= maxBlob) {
						key.back() = PipelineFingerprint(blob->GetBufferPointer(), blob->GetBufferSize());
						cached.resize(sizeof(key) + blob->GetBufferSize());
						std::memcpy(cached.data(), key.data(), sizeof(key));
						std::memcpy(cached.data() + sizeof(key), blob->GetBufferPointer(), blob->GetBufferSize());
						Util::FileHelpers::EnsureDirectoryExists(path.parent_path());
						(void)Util::FileHelpers::WriteFileAtomically(path, { cached.data(), cached.size() }, "Native compute PSO");
					}
				} catch (const std::exception&) {
					// A read-only installation must not disable the live PSO.
				}
			}
		}
		logger::info("[Full Native] {} {} in {:.1f} ms", name, hit ? "cached" : "created",
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
		return result;
	}
}

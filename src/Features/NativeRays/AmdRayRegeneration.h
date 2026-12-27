#pragma once

#include <FidelityFX/api/include/ffx_api_loader.h>
#include <FidelityFX/api/include/dx12/ffx_api_dx12.h>
// Compatibility declarations from the same pinned SDK as the denoiser header.
// The existing upscaling API headers intentionally remain untouched.
#ifndef FFX_API_EFFECT_ID_DENOISER
#define FFX_API_EFFECT_ID_DENOISER 0x00050000u
struct FfxApiFloatCoords3D { float x, y, z; };
struct FfxApiFloat4 { float x, y, z, w; };
struct FfxApiMatrix4x4 { FfxApiFloat4 rows[4]; };
struct FfxApiFloatBounds { float min, max; };
#endif
#ifndef FFX_API_MAKE_EFFECT_SUB_ID
#define FFX_API_MAKE_EFFECT_SUB_ID(effectId, subversion) ((effectId) | (subversion))
#endif
#include <FidelityFX/denoisers/include/ffx_denoiser.h>
#include "SamplingPolicy.h"
#include "../DX12/NativeResourceUpload.h"
#include <directx/d3dx12.h>
#include <array>
#include <cstring>
#include <filesystem>
#include <winrt/base.h>

namespace NativeRays
{
	struct AmdRayRegeneration
	{
		static constexpr uint32_t GroupCount = 2, SignalCount = 4;
		static constexpr uint32_t TextureCount = 18;
		enum Texture : uint32_t { Depth = 0, Motion = 2, Normals = 4, Specular = 6, Diffuse = 8, Input = 10, Output = 14 };
		static constexpr std::array<uint32_t, SignalCount> flags{
			FFX_DENOISER_SIGNAL_DIRECT_DIFFUSE, FFX_DENOISER_SIGNAL_DIRECT_SPECULAR,
			FFX_DENOISER_SIGNAL_INDIRECT_DIFFUSE, FFX_DENOISER_SIGNAL_INDIRECT_SPECULAR
		};
		struct Group
		{
			ffxContext context = nullptr;
			uint32_t width = 0, height = 0, signals = 0, checker = 0;
			bool failed = false, reset = true;
			uint32_t status = FFX_API_RETURN_OK;
		};
		std::array<Group, GroupCount> groups{};
		std::array<winrt::com_ptr<ID3D12Resource>, TextureCount> textures{};
		uint64_t bytes = 0;
		DWORD loadError = ERROR_SUCCESS;

		AmdRayRegeneration() = default;
		AmdRayRegeneration(const AmdRayRegeneration&) = delete;
		AmdRayRegeneration& operator=(const AmdRayRegeneration&) = delete;
		~AmdRayRegeneration()
		{
			for (auto& g : groups)
				if (g.context && api.DestroyContext) api.DestroyContext(&g.context, nullptr);
			if (provider) FreeLibrary(provider);
			if (loader) FreeLibrary(loader);
		}

		static constexpr DXGI_FORMAT Format(uint32_t slot)
		{
			if (slot < Motion) return DXGI_FORMAT_R32_FLOAT;
			if (slot < Normals) return DXGI_FORMAT_R32G32B32A32_FLOAT;
			return DXGI_FORMAT_R16G16B16A16_FLOAT;
		}

		bool Load()
		{
			const auto directory = std::filesystem::absolute(L"Data\\Shaders\\Upscaling\\FidelityFX");
			constexpr DWORD loadFlags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
			loader = LoadLibraryExW((directory / L"amd_fidelityfx_loader_dx12.dll").c_str(), nullptr, loadFlags);
			if (loader) {
				ffxLoadFunctions(&api, loader);
				provider = LoadLibraryExW((directory / L"amd_fidelityfx_denoiser_dx12.dll").c_str(), nullptr, loadFlags);
			}
			if (!loader || !provider)
				loadError = GetLastError();
			else if (!api.CreateContext || !api.DestroyContext || !api.Dispatch)
				loadError = ERROR_PROC_NOT_FOUND;
			return loadError == ERROR_SUCCESS;
		}

		void Describe(uint32_t width, uint32_t height, const SamplingPolicy& sampling)
		{
			const auto layouts = sampling.RegenerationGroups(width, height);
			for (uint32_t i = 0; i < GroupCount; ++i) {
				auto& g = groups[i];
				g.width = layouts[i].width;
				g.height = layouts[i].height;
				g.signals = layouts[i].signals;
				g.checker = layouts[i].checker;
			}
		}

		uint32_t ActiveMask() const
		{
			uint32_t mask = 0;
			for (const auto& g : groups)
				if (g.context && !g.failed) mask |= g.signals;
			return mask;
		}

		static uint32_t SdkFlags(uint32_t mask)
		{
			uint32_t result = 0;
			for (uint32_t i = 0; i < SignalCount; ++i) if (mask & (1u << i)) result |= flags[i];
			return result;
		}

		uint64_t QueryBytes(ID3D12Device* device, const Group& g)
		{
			FfxApiEffectMemoryUsage usage{};
			ffxQueryDescDenoiserGetGPUMemoryUsage query{};
			query.header.type = FFX_API_QUERY_DESC_TYPE_DENOISER_GPU_MEMORY_USAGE;
			query.device = device;
			query.maxRenderSize = { g.width, g.height };
			query.signalFlags = SdkFlags(g.signals);
			query.checkerboardSignalFlags = SdkFlags(g.checker);
			query.gpuMemoryUsage = &usage;
			if (api.Query && api.Query(nullptr, &query.header) == FFX_API_RETURN_OK && usage.totalUsageInBytes)
				return usage.totalUsageInBytes;
			// Conservative fallback if the provider cannot report a prospective allocation.
			return uint64_t(g.width) * g.height * 256u + 128ull * 1024 * 1024;
		}

		bool Create(ID3D12Device* device, Group& g)
		{
			ffxCreateBackendDX12Desc backend{};
			backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
			backend.device = device;
			ffxCreateContextDescDenoiser create{};
			create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_DENOISER;
			create.header.pNext = &backend.header;
			create.version = FFX_DENOISER_VERSION;
			create.maxRenderSize = { g.width, g.height };
			create.signalFlags = SdkFlags(g.signals);
			create.checkerboardSignalFlags = SdkFlags(g.checker);
			g.status = api.CreateContext(&g.context, &create.header, nullptr);
			return g.status == FFX_API_RETURN_OK && g.context;
		}

		/** @brief Admit and allocate one complete set of guides and signals against the remaining budget. */
		uint64_t AllocateGroup(ID3D12Device* device, uint32_t group, uint64_t allowance)
		{
			auto& g = groups[group];
			if (!g.signals)
				return 0;
			std::array<D3D12_RESOURCE_DESC, TextureCount> descriptions{};
			uint64_t required = QueryBytes(device, g);
			const auto describe = [&](uint32_t slot, uint32_t width) {
				descriptions[slot] = CD3DX12_RESOURCE_DESC::Tex2D(Format(slot), width, g.height,
					1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				const auto size = device->GetResourceAllocationInfo(0, 1, &descriptions[slot]).SizeInBytes;
				if (!size || size > UINT64_MAX - required)
					g.failed = true;
				else
					required += size;
			};
			for (uint32_t guide = 0; guide < Input; guide += GroupCount)
				describe(guide + group, g.width);
			for (uint32_t i = 0; i < SignalCount; ++i) if (g.signals & (1u << i)) {
				describe(Input + i, g.checker & (1u << i) ? g.width / 2 : g.width);
				describe(Output + i, g.width);
			}
			if (g.failed || required > allowance || !Create(device, g)) {
				g.failed = true;
				return 0;
			}
			for (uint32_t i = 0; i < descriptions.size(); ++i)
				if (descriptions[i].Width)
					textures[i] = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, descriptions[i],
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeRays::RayRegeneration");
			bytes += required;
			return required;
		}

		uint32_t Dispatch(ID3D12GraphicsCommandList* commands, uint32_t frame, bool reset,
			float jitterX, float jitterY, FfxApiFloatCoords3D delta, const void* view, const void* projection)
		{
			uint32_t succeeded = 0;
			const auto resource = [&](uint32_t index) {
				return ffxApiGetResourceDX12(textures[index].get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
			};
			for (uint32_t group = 0; group < GroupCount; ++group) {
				auto& g = groups[group];
				if (!g.context || g.failed) continue;
				ffxDispatchDescDenoiser dispatch{};
				dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER;
				dispatch.commandList = commands;
				dispatch.linearDepth = resource(Depth + group);
				dispatch.motionVectors = resource(Motion + group);
				dispatch.normals = resource(Normals + group);
				dispatch.specularAlbedo = resource(Specular + group);
				dispatch.diffuseAlbedo = resource(Diffuse + group);
				dispatch.motionVectorScale = { 1.f, 1.f, 1.f };
				dispatch.jitterOffsets = group ? FfxApiFloatCoords2D{
					(jitterX + 0.5f - float(frame & 1u)) * 0.5f,
					(jitterY + 0.5f - float((frame >> 1u) & 1u)) * 0.5f } : FfxApiFloatCoords2D{ jitterX, jitterY };
				dispatch.cameraPositionDelta = delta;
				std::memcpy(&dispatch.view, view, sizeof(dispatch.view));
				std::memcpy(&dispatch.projection, projection, sizeof(dispatch.projection));
				dispatch.linearDepthBounds = { 0.01f, 1000000.f };
				dispatch.renderSize = { g.width, g.height };
				dispatch.frameIndex = frame;
				dispatch.flags = FFX_DENOISER_DISPATCH_NON_ENCODED_ALBEDO;
				if (reset || g.reset) dispatch.flags |= FFX_DENOISER_DISPATCH_RESET;
				ffxDispatchDescDenoiserDirectDiffuse dd{};
				ffxDispatchDescDenoiserDirectSpecular ds{};
				ffxDispatchDescDenoiserIndirectDiffuse id{};
				ffxDispatchDescDenoiserIndirectSpecular is{};
				dd.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER_DIRECT_DIFFUSE;
				ds.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER_DIRECT_SPECULAR;
				id.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER_INDIRECT_DIFFUSE;
				is.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER_INDIRECT_SPECULAR;
				std::array<ffxDispatchDescHeader*, SignalCount> headers{ &dd.header, &ds.header, &id.header, &is.header };
				std::array<FfxApiDenoiserSignal*, SignalCount> signals{ &dd.signal, &ds.signal, &id.signal, &is.signal };
				auto* tail = &dispatch.header;
				for (uint32_t i = 0; i < SignalCount; ++i) if (g.signals & (1u << i)) {
					signals[i]->input = resource(Input + i);
					signals[i]->output = resource(Output + i);
					signals[i]->checkerboardOrigin = (g.checker & (1u << i)) ? ((frame >> (group ? 2u : 0u)) & 1u) : 0u;
					tail->pNext = headers[i];
					tail = headers[i];
				}
				g.status = api.Dispatch(&g.context, &dispatch.header);
				if (g.status != FFX_API_RETURN_OK) g.failed = true;
				else { g.reset = false; succeeded |= g.signals; }
			}
			return succeeded;
		}
	private:
		HMODULE loader = nullptr, provider = nullptr;
		ffxFunctions api{};
	};
}

#pragma once

#include "RadianceCachePolicy.h"
#include <FidelityFX/api/include/ffx_api_loader.h>
#include <FidelityFX/api/include/dx12/ffx_api_dx12.h>
// The existing upscaler vendor headers predate the effect IDs. Keep their ABI
// intact and use the exact radiance-cache declaration from the pinned SDK.
#ifndef FFX_API_EFFECT_ID_RADIANCECACHE
#define FFX_API_EFFECT_ID_RADIANCECACHE 0x00060000u
#endif
#ifndef FFX_API_MAKE_EFFECT_SUB_ID
#define FFX_API_MAKE_EFFECT_SUB_ID(effectId, subversion) ((effectId) | (subversion))
#endif
#include <FidelityFX/radiancecache/include/ffx_radiancecache.h>
#include <array>
#include <cmath>
#include <filesystem>
#include <memory>
#include <winrt/base.h>

namespace NativeRays
{
	// Layout consumed by the AMD SDK: float3 + float2 + float2 + float3 + float.
	struct AmdCacheInput { float position[3], normal[2], viewDir[2], albedo[3], roughness; };
	struct AmdCacheOutput { float radiance[3]; };
	static_assert(sizeof(AmdCacheInput) == 44 && sizeof(AmdCacheOutput) == 12);
	inline constexpr uint32_t kAmdWarmupFrames = 16;
	inline constexpr uint32_t kAmdMappingStride = 20;

	// The native frame's retirement fence pins this object, its context, and all
	// six buffers until the final dispatch using them has completed.
	struct AmdRadianceCache
	{
		enum Buffer : size_t { PredictionInput, PredictionOutput, TrainInput, TrainTarget, Counters, PixelMapping, Count };
		std::array<winrt::com_ptr<ID3D12Resource>, Count> buffers;
		std::array<float, 4> origin{ 0, 0, 0, 1.f / 65536.f };
		uint32_t frames = 0, scope = 0;
		uint64_t generation = 0;
		bool reset = true, failed = false;
		uint64_t bytes = 0;

		AmdRadianceCache() = default;
		AmdRadianceCache(const AmdRadianceCache&) = delete;
		AmdRadianceCache& operator=(const AmdRadianceCache&) = delete;
		~AmdRadianceCache()
		{
			if (context && api.DestroyContext)
				api.DestroyContext(&context, nullptr);
			if (provider) FreeLibrary(provider);
			if (loader) FreeLibrary(loader);
		}

		bool Initialize(ID3D12Device* device, uint32_t pixels, uint32_t trainingPeriod = kAmdTrainingPeriod)
		{
			const auto directory = std::filesystem::absolute(L"Data\\Shaders\\Upscaling\\FidelityFX");
			constexpr DWORD flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
			loader = LoadLibraryExW((directory / L"amd_fidelityfx_loader_dx12.dll").c_str(), nullptr, flags);
			if (!loader) return false;
			ffxLoadFunctions(&api, loader);
			if (!api.CreateContext || !api.DestroyContext || !api.Dispatch) return false;
			provider = LoadLibraryExW((directory / L"amd_fidelityfx_radiancecache_dx12.dll").c_str(), nullptr, flags);
			if (!provider) return false;
			ffxCreateBackendDX12Desc backend{};
			backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
			backend.device = device;
			ffxCreateContextDescRadianceCache create{};
			create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_RADIANCECACHE;
			create.header.pNext = &backend.header;
			create.version = FFX_RADIANCECACHE_VERSION;
			create.flags = FFX_RADIANCE_CACHE_CONTEXT_TRY_FORCE_WMMA;
			create.maxInferenceSampleCount = pixels;
			create.maxTrainingSampleCount = AmdTrainingCapacity(pixels, trainingPeriod);
			return api.CreateContext(&context, &create.header, nullptr) == FFX_API_RETURN_OK && context;
		}

		void SetOrigin(float x, float y, float z, uint32_t newScope, uint64_t newGeneration, bool discontinuity, float halfExtent = 32768.f)
		{
			if (discontinuity || scope != newScope || generation != newGeneration || frames == 0 || std::abs(x-origin[0]) > halfExtent * 0.5f ||
				std::abs(y-origin[1]) > halfExtent * 0.5f || std::abs(z-origin[2]) > halfExtent * 0.5f) {
				origin = { x, y, z, 1.f / (halfExtent * 2.f) };
				scope = newScope;
				generation = newGeneration;
				reset = true;
				frames = 0;
			}
		}

		bool Dispatch(ID3D12GraphicsCommandList* commands, bool train, bool infer)
		{
			if (!context || failed || (!train && !infer)) return false;
			const auto resource = [&](Buffer index, uint32_t stride) {
				auto value = ffxApiGetResourceDX12(buffers[index].get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
				value.description.stride = stride;
				return value;
			};
			ffxDispatchDescRadianceCache dispatch{};
			dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_RADIANCECACHE;
			dispatch.commandList = commands;
			dispatch.predictionInputs = resource(PredictionInput, sizeof(AmdCacheInput));
			dispatch.predictionOutputs = resource(PredictionOutput, sizeof(AmdCacheOutput));
			dispatch.trainInputs = resource(TrainInput, sizeof(AmdCacheInput));
			dispatch.trainTargets = resource(TrainTarget, sizeof(AmdCacheOutput));
			dispatch.sampleCounters = resource(Counters, sizeof(uint32_t));
			dispatch.sampleCounters.description.format = FFX_API_SURFACE_FORMAT_R32_UINT;
			dispatch.flags = FFX_RADIANCE_CACHE_CLEAR_ALL_COUNTERS;
			if (train) dispatch.flags |= FFX_RADIANCE_CACHE_DISPATCH_TRAINING;
			if (infer) dispatch.flags |= FFX_RADIANCE_CACHE_DISPATCH_INFERENCE;
			if (reset) dispatch.flags |= FFX_RADIANCE_CACHE_RESET;
			if (api.Dispatch(&context, &dispatch.header) != FFX_API_RETURN_OK) {
				failed = true;
				return false;
			}
			reset = false;
			if (train && frames < UINT32_MAX) ++frames;
			return true;
		}

	private:
		HMODULE loader = nullptr, provider = nullptr;
		ffxFunctions api{};
		ffxContext context = nullptr;
	};
}

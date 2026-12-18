#include "NativePrimaryVisibility.h"
#include "NativeProjectionPolicy.h"
#include "../NativeRays/LightPublication.h"
#include "../NativeRays/RadianceHistoryPolicy.h"
#include "../NativeRays/AmdRadianceCache.h"
#include "../NativeRays/AmdRayRegeneration.h"
#include "../../../package/Shaders/Common/NativePrimaryVisibilityABI.hlsli"

#include "DX12GpuRetirement.h"
#include "DX12NativeCharacterCasters.h"
#include "../NativeGeometry/NativeGeometry.h"
#include "DX12TaskScheduler.h"
#include "GraphicsInterop.h"
#include "NativeResourceUpload.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <DirectXTex.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <cmath>
#include <bit>
#include <directx/d3dx12.h>
#include <mutex>
#include <chrono>
#include <thread>
#include <stdexcept>
#include <utility>
#include <unordered_map>

namespace DX12Native
{
	namespace
	{
		constexpr uint64_t kMaxBytecodeBytes = 4 * VideoMemoryBudget::kMiB;
		constexpr uint64_t kTableAlignment = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
		constexpr uint32_t kGuideCount = 4;
		using RayRegeneration = NativeRays::AmdRayRegeneration;
		constexpr uint32_t kBaseImageUavCount = 1 + kGuideCount;
		constexpr uint32_t kImageUavCount = kBaseImageUavCount + RayRegeneration::TextureCount;
		constexpr std::array<DXGI_FORMAT, kGuideCount> kGuideFormats{
			DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM
		};
		struct Constants
		{
			Matrix inverseProjection, inverseView;
			float4 positionAdjust;
			uint32_t width, height, projectionMode, diagnosticMode;
			Matrix viewProjection;
			uint32_t sceneDomains, surfaceCount, diffuseCount, geometryBufferCount;
			uint32_t dynamicPartCount, padding[3]{};
			Matrix unjitteredViewProjection, previousViewProjection;
			float4 previousPositionAdjust;
			uint32_t guideFlags, guidePadding[3]{};
			std::array<float, 4> sunDirection{}, sunColor{}, ambient{}, ambientX{}, ambientY{}, ambientZ{}, skySunColor{};
			std::array<float, 4> skyUpper{}, skyLower{}, skyHorizon{}, fogNearColor{}, fogFarColor{}, fogParameters{}, surfaceEnvironment{};
			std::array<float, 4> winterAngles{}, winterClimate{}, winterMap{}, winterMainTint{}, winterAltTint{}, winterOptions{};
			std::array<uint32_t, 8> winterTextureIndices{};
			std::array<float, 4> amdCacheOrigin{}, rayTuning{}, cacheTuning{}, exposureSettings{}, exposureTemporal{};
			std::array<float, 12> transportTuning{};
		};
		static_assert(offsetof(Constants, viewProjection) == 160);
		static_assert(offsetof(Constants, unjitteredViewProjection) == 256);
		static_assert(sizeof(Constants) == 896);
		constexpr auto kConstantBytes = (sizeof(Constants) + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1) &
			~size_t(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1);

		enum class PrimaryPass : uint32_t { Visibility = 0, Reconstruction = 3, CacheClear = 4, AmdCacheClear = 5, AmdCacheApply = 6, AmdCacheRecover = 7, RayRegenerationPack = 8, MeterExposure = 9, ApplyExposure = 10, Particles = 11 };

		// Compact per-tile lists share the frame-owned raw light upload. Offsets
		// are absolute bytes. A tile retains its nearest layers on overflow.
		void AppendParticles(std::vector<uint32_t>& words, Constants& c, const NativeRays::ParticleFrame& frame,
			const std::vector<std::array<uint32_t, 2>>& textures)
		{
			constexpr uint32_t tileSize = 32, maxLayers = 64;
			struct Sprite {
				float x, y, rx, ry, depth, radius;
				uint32_t texture, blendCode;
				std::array<float, 4> color, uvTransform;
				uint32_t palette, flags;
				float cosine, sine, softDepth;
				uint32_t alphaTest;
				float HalfWidth() const { return std::abs(cosine) * rx + std::abs(sine) * ry; }
				float HalfHeight() const { return std::abs(sine) * rx + std::abs(cosine) * ry; }
			};
			static_assert(sizeof(Sprite) == 88);
			float matrix[4][4];
			static_assert(sizeof(matrix) == sizeof(c.viewProjection));
			std::memcpy(matrix, &c.viewProjection, sizeof(matrix));
			const auto axisScale = [&](unsigned i) {
				return std::sqrt(matrix[i][0] * matrix[i][0] + matrix[i][1] * matrix[i][1] + matrix[i][2] * matrix[i][2]);
			};
			const float sx = 0.5f * c.width * axisScale(0), sy = 0.5f * c.height * axisScale(1);
			std::vector<Sprite> sprites;
			sprites.reserve(frame.count);
			for (size_t i = 0; i < frame.emitters.size(); ++i) {
				const auto& emitter = frame.emitters[i];
				if (textures[i][0] >= c.diffuseCount) continue;
				for (const auto& particle : emitter.particles) {
					const auto& pos = particle.positionRadius;
					const float x = pos[0] - c.positionAdjust.x, y = pos[1] - c.positionAdjust.y, z = pos[2] - c.positionAdjust.z;
					const auto clip = [&](unsigned j) { return matrix[j][0]*x + matrix[j][1]*y + matrix[j][2]*z + matrix[j][3]; };
					const float w = clip(3);
					if (!(w > 0.001f)) continue;
					const float px = (0.5f + 0.5f * clip(0) / w) * c.width, py = (0.5f - 0.5f * clip(1) / w) * c.height;
					const float rx = sx * pos[3] * emitter.aspect / w, ry = sy * pos[3] / w;
					if (!std::isfinite(px + py + rx + ry) || rx < 0.25f || ry < 0.25f) continue;
					const float depth = clip(2) / w;
					if (!(depth >= 0.f && depth <= 1.f)) continue;
					const Sprite sprite{ px, py, rx, ry, depth, pos[3], textures[i][0], emitter.blendCode, particle.color,
						emitter.uvTransform, textures[i][1], emitter.paletteFlags, std::cos(particle.angle), std::sin(particle.angle),
						emitter.softDepth, emitter.alphaTest };
					const float hx = sprite.HalfWidth(), hy = sprite.HalfHeight();
					if (px + hx >= 0 && px - hx < c.width && py + hy >= 0 && py - hy < c.height)
						sprites.push_back(sprite);
				}
			}
			if (sprites.empty()) return;
			const bool reverse = (c.guideFlags & 2u) != 0;
			std::stable_sort(sprites.begin(), sprites.end(), [reverse](const Sprite& a, const Sprite& b) {
				return reverse ? a.depth > b.depth : a.depth < b.depth;
			});
			const uint32_t cols = (c.width + tileSize - 1) / tileSize, rows = (c.height + tileSize - 1) / tileSize;
			std::vector<std::vector<uint32_t>> tiles(size_t(cols) * rows);
			for (const auto& s : sprites) {
				const float hx = s.HalfWidth(), hy = s.HalfHeight();
				const auto address = uint32_t(words.size() * 4);
				const auto packed = std::bit_cast<std::array<uint32_t, sizeof(Sprite) / 4>>(s);
				words.insert(words.end(), packed.begin(), packed.end());
				const auto tile = [](float p, uint32_t extent) { return uint32_t(std::clamp(p, 0.f, float(extent - 1))) / tileSize; };
				for (auto y = tile(s.y - hy, c.height); y <= tile(s.y + hy, c.height); ++y)
					for (auto x = tile(s.x - hx, c.width); x <= tile(s.x + hx, c.width); ++x) {
						auto& list = tiles[y * cols + x];
						if (list.size() < maxLayers) list.push_back(address);
					}
			}
			const size_t table = words.size();
			words.resize(table + tiles.size() * 2);
			c.padding[0] = uint32_t(table * 4);
			c.padding[1] = cols;
			c.padding[2] = tileSize;
			for (size_t i = 0; i < tiles.size(); ++i) {
				const auto& list = tiles[i];
				words[table + i*2] = uint32_t(words.size() * 4);
				words[table + i*2 + 1] = uint32_t(list.size());
				words.insert(words.end(), list.rbegin(), list.rend());
			}
		}

		struct Pipeline
		{
			winrt::com_ptr<ID3D12RootSignature> root;
			winrt::com_ptr<ID3D12StateObject> state;
			winrt::com_ptr<ID3D12Resource> table;

			explicit Pipeline(ID3D12Device5* device)
			{
				D3D12_DESCRIPTOR_RANGE ranges[]{
					{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kBaseImageUavCount, 1, 0, 0 },
					{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, RayRegeneration::TextureCount, 17, 0, kBaseImageUavCount },
					{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 3, 0, 0 },
					{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0 }
				};
				D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
				DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
				if (options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_2)
					throw std::runtime_error("Native primary visibility requires resource binding tier 2 or higher");
				D3D12_ROOT_PARAMETER params[24]{};
				params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
				params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
				params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				params[3].DescriptorTable = { 2, &ranges[0] };
				params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				params[4].Descriptor.ShaderRegister = 1;
				params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				params[5].Descriptor.ShaderRegister = 2;
				params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				params[6].DescriptorTable = { 1, &ranges[2] };
				params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				params[7].DescriptorTable = { 1, &ranges[3] };
				params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				params[8].Descriptor.RegisterSpace = 2;
				params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				params[9].Descriptor.RegisterSpace = 3;
				params[10].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				params[10].Descriptor.RegisterSpace = 4;
				for (uint32_t i = 0; i < 11; ++i) {
					params[11 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
					params[11 + i].Descriptor.ShaderRegister = 6 + i;
				}
				params[22].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
				params[22].Constants = { 1, 0, 1 };
				params[23].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
				params[23].Descriptor.ShaderRegister = 35;
				D3D12_STATIC_SAMPLER_DESC sampler{};
				sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
				sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
				sampler.MaxAnisotropy = 1;
				sampler.MaxLOD = D3D12_FLOAT32_MAX;
				sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
				sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
				const D3D12_ROOT_SIGNATURE_DESC signature{ UINT(std::size(params)), params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE };
				winrt::com_ptr<ID3DBlob> serialized, errors;
				const auto serializedResult = D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put());
				if (FAILED(serializedResult) && errors)
					logger::error("[NativeVisibility] Root signature: {}", std::string_view(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
				DX::ThrowIfFailed(serializedResult);
				DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(root.put())));

				const auto bytes = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "NativePrimaryVisibility.dxil", kMaxBytecodeBytes);
				const D3D12_EXPORT_DESC exports[]{
					{ L"PrimaryRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"PrimaryMiss", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"PrimaryClosestHit", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"PrimaryAnyHit", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"ReconstructRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"ClearSpatialCacheRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"ClearAmdCacheRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"ApplyAmdCacheRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"RecoverAmdCacheRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"PackRayRegenerationRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"MeterNativeExposureRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"ApplyNativeExposureRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"CompositeNativeParticles", nullptr, D3D12_EXPORT_FLAG_NONE }
				};
				const D3D12_DXIL_LIBRARY_DESC library{ { bytes.data(), bytes.size() }, UINT(std::size(exports)), exports };
				D3D12_HIT_GROUP_DESC hit{};
				hit.HitGroupExport = L"PrimaryHitGroup";
				hit.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
				hit.ClosestHitShaderImport = L"PrimaryClosestHit";
				hit.AnyHitShaderImport = L"PrimaryAnyHit";
				const D3D12_RAYTRACING_SHADER_CONFIG shaderConfig{ uint32_t(kPrimaryVisibilityRecordBytes), 2 * sizeof(float) };
				const D3D12_GLOBAL_ROOT_SIGNATURE globalRoot{ root.get() };
				const D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig{ 1 };
				const D3D12_STATE_SUBOBJECT subobjects[]{
					{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &library },
					{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hit },
					{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &shaderConfig },
					{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &globalRoot },
					{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipelineConfig }
				};
				const D3D12_STATE_OBJECT_DESC description{ D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, subobjects };
				DX::ThrowIfFailed(device->CreateStateObject(&description, IID_PPV_ARGS(state.put())));
				winrt::com_ptr<ID3D12StateObjectProperties> properties;
				DX::ThrowIfFailed(state->QueryInterface(IID_PPV_ARGS(properties.put())));
				const wchar_t* names[]{ L"PrimaryRayGen", L"PrimaryMiss", L"PrimaryHitGroup", L"ReconstructRayGen", L"ClearSpatialCacheRayGen", L"ClearAmdCacheRayGen", L"ApplyAmdCacheRayGen", L"RecoverAmdCacheRayGen", L"PackRayRegenerationRayGen", L"MeterNativeExposureRayGen", L"ApplyNativeExposureRayGen", L"CompositeNativeParticles" };
				std::array<std::byte, std::size(names) * kTableAlignment> records{};
				for (size_t i = 0; i < std::size(names); ++i) {
					const auto* identifier = properties->GetShaderIdentifier(names[i]);
					if (!identifier)
						throw std::runtime_error("Native primary shader identifier unavailable");
					std::memcpy(records.data() + i * kTableAlignment, identifier, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
				}
				table = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD,
					CD3DX12_RESOURCE_DESC::Buffer(records.size()), D3D12_RESOURCE_STATE_GENERIC_READ);
				Util::WriteNativeUpload(table.get(), records.data(), records.size());
			}

			void Dispatch(ID3D12GraphicsCommandList4* commands, uint32_t width, uint32_t height, PrimaryPass pass = PrimaryPass::Visibility) const
			{
				const auto address = table->GetGPUVirtualAddress();
				D3D12_DISPATCH_RAYS_DESC rays{};
				rays.RayGenerationShaderRecord = { address + uint32_t(pass) * kTableAlignment, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES };
				rays.MissShaderTable = { address + kTableAlignment, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES };
				rays.HitGroupTable = { address + 2 * kTableAlignment, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES };
				rays.Width = width;
				rays.Height = height;
				rays.Depth = 1;
				commands->SetPipelineState1(state.get());
				commands->DispatchRays(&rays);
			}
		};

		// All three buffers are private to the ordered native direct queue. Frame
		// ownership pins the allocation across resize/reset until its last dispatch retires.
		struct RadianceHistory
		{
			NativeComposite::Extent extent;
			winrt::com_ptr<ID3D12Resource> scratch;
			std::array<winrt::com_ptr<ID3D12Resource>, 2> history, cache;
			std::optional<NativeComposite::FrameIdentity> identity;
			uint32_t current = 0, scope = 0, samplingKey = 0, layoutKey = 0;
			uint64_t geometryRevision = 0;
			bool cachePreviousValid = false, cacheInitialized = false;
			NativeRays::RadianceCacheMode cacheRequested = NativeRays::RadianceCacheMode::Off;
			std::unique_ptr<NativeRays::AmdRadianceCache> amdCache;
			std::unique_ptr<RayRegeneration> regeneration;
			bool regenerationRequested = false, filterEnabled = true;
			std::array<float, 4> rayTuning{};
			std::array<float, 6> cacheTuning{};
			std::array<float, 12> transportTuning{};
			bool valid = false, previousValid = false;
			uint64_t bytes = 0, cacheBytes = 0;
		};

		std::shared_ptr<RadianceHistory> CreateRadianceHistory(ID3D12Device* device, NativeComposite::Extent extent, uint64_t tracked, NativeRays::RadianceCacheMode cacheRequested, const NativeRays::SamplingPolicy& sampling, bool regenerationRequested, bool filterEnabled,
			const std::array<float, 4>& rayTuning, const std::array<float, 6>& cacheTuning)
		{
			const auto pixels = uint64_t(extent.width) * extent.height;
			const auto rawDesc = CD3DX12_RESOURCE_DESC::Buffer(sampling.RawBytes(extent.width, extent.height),
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto historyDesc = CD3DX12_RESOURCE_DESC::Buffer(pixels * kNativeRadianceHistoryRecordBytes,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto rawBytes = device->GetResourceAllocationInfo(0, 1, &rawDesc).SizeInBytes;
			const auto historyBytes = device->GetResourceAllocationInfo(0, 1, &historyDesc).SizeInBytes;
			const auto allowance = VideoMemoryBudget{}.Query(device, tracked).effectiveBytes;
			auto result = std::make_shared<RadianceHistory>();
			result->extent = extent;
			result->cacheRequested = cacheRequested;
			result->layoutKey = sampling.PackLayout();
			result->regenerationRequested = regenerationRequested;
			result->filterEnabled = filterEnabled;
			result->rayTuning = rayTuning;
			result->cacheTuning = cacheTuning;
			if ((filterEnabled || regenerationRequested || cacheRequested == NativeRays::RadianceCacheMode::AmdFsr) &&
				NativeRays::AdmitRadianceHistory(rawBytes, historyBytes, tracked, allowance)) {
				try {
					result->scratch = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, rawDesc,
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeRays::RawRadiance");
					for (auto& buffer : result->history)
						buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, historyDesc,
							D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeRays::RadianceHistory");
					result->bytes = rawBytes + historyBytes * 2;
				} catch (const std::exception&) {
					result->scratch = nullptr;
					result->history = {};
				}
			}
			if (regenerationRequested && result->scratch) {
				try {
					auto rr = std::make_unique<RayRegeneration>();
					rr->Describe(extent.width, extent.height, sampling);
					if (rr->Load()) {
						for (uint32_t group = 0; group < RayRegeneration::GroupCount; ++group) {
							auto& g = rr->groups[group];
							if (!g.signals) continue;
							std::array<D3D12_RESOURCE_DESC, RayRegeneration::TextureCount> descriptions{};
							uint64_t bytes = rr->QueryBytes(device, g);
							const auto describe = [&](uint32_t slot, uint32_t width) {
								descriptions[slot] = CD3DX12_RESOURCE_DESC::Tex2D(RayRegeneration::Format(slot), width, g.height,
									1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
								bytes += device->GetResourceAllocationInfo(0, 1, &descriptions[slot]).SizeInBytes;
							};
							for (uint32_t guide = 0; guide < RayRegeneration::Input; guide += 2)
								describe(guide + group, g.width);
							for (uint32_t i = 0; i < RayRegeneration::SignalCount; ++i) if (g.signals & (1u << i)) {
								describe(RayRegeneration::Input + i, g.checker & (1u << i) ? g.width / 2 : g.width);
								describe(RayRegeneration::Output + i, g.width);
							}
							if (tracked + result->bytes <= allowance && bytes <= allowance - tracked - result->bytes && rr->Create(device, g)) {
								for (uint32_t i = 0; i < descriptions.size(); ++i)
									if (descriptions[i].Width)
										rr->textures[i] = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, descriptions[i],
											D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeRays::RayRegeneration");
								rr->bytes += bytes;
								result->bytes += bytes;
							} else g.failed = true;
						}
						if (rr->ActiveMask()) result->regeneration = std::move(rr);
					}
				} catch (const std::exception& e) {
					logger::warn("[NativeRays] AMD Ray Regeneration unavailable: {}", e.what());
				}
			}
			const auto cacheDesc = CD3DX12_RESOURCE_DESC::Buffer(uint64_t(kNativeCacheEntries) * kNativeCacheRecordBytes,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto cacheBytes = device->GetResourceAllocationInfo(0, 1, &cacheDesc).SizeInBytes;
			if (cacheRequested == NativeRays::RadianceCacheMode::NativeSpatial && NativeRays::AdmitRadianceCache(cacheBytes, tracked + result->bytes, allowance)) {
				try {
					for (auto& buffer : result->cache)
						buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, cacheDesc,
							D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeRays::SpatialRadianceCache");
					result->cacheBytes = cacheBytes * 2;
					result->bytes += result->cacheBytes;
				} catch (const std::exception&) {
					result->cache = {};
				}
			}
			if (cacheRequested == NativeRays::RadianceCacheMode::AmdFsr && result->scratch && pixels <= UINT32_MAX / 44u) {
				try {
					using Cache = NativeRays::AmdRadianceCache;
					const auto training = NativeRays::AmdTrainingCapacity(uint32_t(pixels), uint32_t(cacheTuning[3]));
					const std::array<uint64_t, Cache::Count> sizes{
						pixels * sizeof(NativeRays::AmdCacheInput), pixels * sizeof(NativeRays::AmdCacheOutput),
						uint64_t(training) * sizeof(NativeRays::AmdCacheInput), uint64_t(training) * sizeof(NativeRays::AmdCacheOutput),
						2 * sizeof(uint32_t), pixels * NativeRays::kAmdMappingStride };
					std::array<D3D12_RESOURCE_DESC, Cache::Count> descs{};
					// Conservative reserve for the SDK's private model allocations.
					uint64_t bytes = 128ull * VideoMemoryBudget::kMiB;
					for (size_t i = 0; i < descs.size(); ++i) {
						descs[i] = CD3DX12_RESOURCE_DESC::Buffer(sizes[i], D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
						bytes += device->GetResourceAllocationInfo(0, 1, &descs[i]).SizeInBytes;
					}
					if (tracked + result->bytes <= allowance && bytes <= allowance - tracked - result->bytes) {
						auto amd = std::make_unique<Cache>();
						if (amd->Initialize(device, uint32_t(pixels), uint32_t(cacheTuning[3]))) {
							for (size_t i = 0; i < descs.size(); ++i)
								amd->buffers[i] = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, descs[i],
									D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeRays::AMDCache");
							amd->bytes = bytes;
							result->cacheBytes = bytes;
							result->bytes += bytes;
							result->amdCache = std::move(amd);
						} else {
							logger::warn("[NativeRays] AMD radiance cache context unavailable");
						}
					}
				} catch (const std::exception& e) {
					logger::warn("[NativeRays] AMD radiance cache unavailable: {}", e.what());
				}
			}
			return result->bytes ? result : nullptr;
		}

		struct Frame
		{
			NativeComposite::Extent extent;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			bool traversal = false, particleLoads = false;
			uint64_t allocationBytes = 0, readyValue = 0;
			SharedFence ready, consumed;
			std::unique_ptr<WrappedResource> color;
			winrt::com_ptr<ID3D11Texture2D> texture11;
			winrt::com_ptr<ID3D12Resource> visibility, constants, diffuseReady, lightingGrid, exposure;
			std::array<winrt::com_ptr<ID3D12Resource>, kGuideCount> guides;
			winrt::com_ptr<ID3D12DescriptorHeap> descriptors, clearDescriptors;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
			std::shared_ptr<const Pipeline> pipeline;
			std::shared_ptr<RadianceHistory> radiance;
			std::shared_ptr<const TopLevel> scene;
			std::shared_ptr<const CharacterCasterFrame> characters, previousCharacters;
			std::shared_ptr<const NativeGeometry::Publication> descriptorGeometry;
			bool dynamicDescriptors = false;
			winrt::com_ptr<ID3D12Resource> dynamicPartTable;
			uint32_t dynamicPartCount = 0, geometryBufferCount = 0;
			NativeTextures::DiffuseSnapshot diffuseTextures;
			std::vector<uint8_t> linearTextures;
			uint64_t lightGridSerial = 0;
#ifdef TRACY_ENABLE
			winrt::com_ptr<ID3D12QueryHeap> timestamps;
			winrt::com_ptr<ID3D12Resource> timestampReadback;
			uint64_t timestampFrequency = 0;
			bool timingPending = false;
#endif
		};

		// Resources from a different native device must never be bound by GPU address.
		bool SameDevice(ID3D12DeviceChild* child, ID3D12Device* expected)
		{
			winrt::com_ptr<ID3D12Device> owner;
			return child && expected && SUCCEEDED(child->GetDevice(IID_PPV_ARGS(owner.put()))) && owner.get() == expected;
		}

		struct DynamicBindings
		{
			std::vector<NativeGeometry::DynamicPartRecord> parts;
			std::vector<ID3D12Resource*> buffers;
			NativeMaterials::TextureBindings textures;
			std::vector<uint32_t> alphaPaths;
		};

		const CharacterCasterFrame* ActorTopology(const CharacterCasterFrame* frame, CharacterSurface::Kind kind)
		{
			if (!frame)
				return nullptr;
			if (kind == CharacterSurface::Kind::PlayerGroup && frame->playerSource)
				return frame->playerSource.get();
			if (kind == CharacterSurface::Kind::NPCGroup && frame->actorSource)
				return frame->actorSource.get();
			return frame;
		}

		const CharacterSurface* CompatiblePrevious(const CharacterCasterFrame* current, const CharacterCasterFrame* previous,
			const CharacterSurface& source)
		{
			if (!previous || !current || current->scope != previous->scope || source.kind == CharacterSurface::Kind::RigidMover)
				return nullptr;
			const auto* oldTopology = ActorTopology(previous, source.kind);
			const auto* newTopology = ActorTopology(current, source.kind);
			if (!oldTopology || !newTopology || oldTopology->topologyIndices.empty() ||
				oldTopology->topologyIndices != newTopology->topologyIndices)
				return nullptr;
			for (const auto& candidate : previous->surfaces) {
				if (candidate.kind != source.kind || !candidate.renderPositions || candidate.vertexCount != source.vertexCount ||
					uint64_t(candidate.vertexCount) * 12u > candidate.renderPositions->GetDesc().Width ||
					!candidate.partRecords || candidate.partRecords->size() != source.partRecords->size())
					continue;
				const auto compatible = std::ranges::equal(*candidate.partRecords, *source.partRecords, [](const auto& a, const auto& b) {
					return a.objectIdentity && a.objectIdentity == b.objectIdentity && a.sourceVertices == b.sourceVertices && a.firstPrimitive == b.firstPrimitive &&
						a.primitiveCount == b.primitiveCount && a.firstVertex == b.firstVertex && a.vertexCount == b.vertexCount;
				});
				if (compatible)
					return &candidate;
			}
			return nullptr;
		}

		DynamicBindings CollectDynamicBindings(const NativeGeometry::Publication* geometry, const CharacterCasterFrame* characters,
			const CharacterCasterFrame* previous)
		{
			using namespace NativeGeometry;
			DynamicBindings result;
			if (geometry) {
				result.textures.paths = geometry->diffusePaths;
				result.textures.linear = geometry->linearTextures;
			}
			if (!characters)
				return result;
			const auto bufferBase = geometry ? uint32_t(geometry->buffers.size()) : 0u;
			std::unordered_map<ID3D12Resource*, uint32_t> bufferIndices;
			result.textures.IndexExisting();
			const auto bufferIndex = [&](ID3D12Resource* resource) {
				const auto [found, inserted] = bufferIndices.try_emplace(resource, bufferBase + uint32_t(result.buffers.size()));
				if (inserted)
					result.buffers.push_back(resource);
				return found->second;
			};
			// Match against the preceding rendered publication, not an earlier
			// same-frame TLAS. Index once instead of scanning for every mover.
			std::unordered_map<uintptr_t, const CharacterSurface*> previousMovers;
			if (previous && previous->scope == characters->scope)
				for (const auto& candidate : previous->surfaces)
					if (candidate.kind == CharacterSurface::Kind::RigidMover && candidate.objectIdentity)
						previousMovers.emplace(candidate.objectIdentity, &candidate);
			for (uint32_t instance = 0; instance < characters->surfaces.size(); ++instance) {
				const auto& source = characters->surfaces[instance];
				if (!source.partRecords || !source.renderPositions || !source.renderIndices ||
					uint64_t(source.vertexCount) * 12u > source.renderPositions->GetDesc().Width ||
					uint64_t(source.triangleCount) * 12u > source.renderIndices->GetDesc().Width)
					continue;
				const auto positionBuffer = bufferIndex(source.renderPositions.get());
				const auto indexBuffer = bufferIndex(source.renderIndices.get());
				const auto* previousSurface = CompatiblePrevious(characters, previous, source);
				const CharacterSurface* previousMover = nullptr;
				if (source.kind == CharacterSurface::Kind::RigidMover) {
					const auto prior = previousMovers.find(source.objectIdentity);
					if (prior != previousMovers.end()) {
						const auto& old = *prior->second;
						if (old.renderPositions && old.vertexCount == source.vertexCount && old.triangleCount == source.triangleCount &&
							old.renderPositions->GetDesc().Width >= uint64_t(source.vertexCount) * 12u) {
							if (old.renderPositions.get() == source.renderPositions.get())
								previousMover = &old;
							else if (source.deformationTopology && old.deformationTopology == source.deformationTopology &&
								old.partRecords && !old.partRecords->empty() && !source.partRecords->empty() &&
								old.partRecords->front().sourceVertices == source.partRecords->front().sourceVertices)
								previousMover = previousSurface = &old;
						}
					}
				}
				const auto previousBuffer = previousSurface ? bufferIndex(previousSurface->renderPositions.get()) : UINT32_MAX;
				for (size_t i = 0; i < source.partRecords->size(); ++i) {
					const auto& part = (*source.partRecords)[i];
					if (!ValidDynamicRange(part.firstPrimitive, part.primitiveCount, source.triangleCount) ||
						!ValidDynamicRange(part.firstVertex, part.vertexCount, source.vertexCount))
						continue;
					auto& entry = result.parts.emplace_back();
					entry.instance = instance;
					entry.firstPrimitive = part.firstPrimitive;
					entry.firstVertex = part.firstVertex;
					entry.indexBuffer = indexBuffer;
					auto& record = entry.surface;
					record.bufferIndex = positionBuffer;
					record.indexOffset = part.firstPrimitive * 12u;
					record.triangleCount = part.primitiveCount;
					record.vertexCount = source.vertexCount;
					record.flags = kGeometryHasTriangles;
					if (previousBuffer != UINT32_MAX) {
						record.previousPositionBuffer = previousBuffer;
						record.flags |= kGeometryHasPreviousPositions;
					}
					// A recycled geometry address must not inherit history from a different mesh.
					const auto identity = uint64_t(part.objectIdentity) ^ (uint64_t(part.sourceVertices) * 0x9e3779b97f4a7c15ull) ^
						(uint64_t(part.vertexCount) << 32) ^ uint64_t(part.primitiveCount);
					record.stableIdentityLow = uint32_t(identity);
					record.stableIdentityHigh = uint32_t(identity >> 32);
					record.transform = source.transform;
					if (previousMover) {
						record.previousTransform = previousMover->transform;
						record.flags |= kGeometryHasPreviousTransform;
					}
					if (source.kind == CharacterSurface::Kind::RigidMover)
						record.flags |= kGeometryRigidMover;
					record.materialIdentityLow = uint32_t(part.material.identity);
					record.materialIdentityHigh = uint32_t(part.material.identity >> 32);
					record.materialKind = uint32_t(part.material.kind);
					record.materialFeatures = part.material.features;
					if (source.renderAttributes && source.renderAttributes->buffer && part.attributes &&
						i < source.renderAttributes->offsets.size() && source.renderAttributes->offsets[i] != UINT32_MAX) {
						record.attributeBuffer = bufferIndex(source.renderAttributes->buffer.get());
						record.attributeOffset = source.renderAttributes->offsets[i];
						record.attributeVertexCount = part.vertexCount;
						// Actor directions are transformed by the same GPU skinning dispatch as their positions.
						const bool posed = source.renderAttributes->posed;
						record.flags |= part.attributes->flags &
							(source.kind == CharacterSurface::Kind::RigidMover || posed ? UINT32_MAX : (kGeometryHasUV | kGeometryHasColor));
						if (posed) {
							record.flags |= kGeometryPosedAttributes;
							record.flags &= ~kGeometryHasLandWeights;
						} else if (!part.attributes->landWeights.empty()) {
							record.landWeightOffset = record.attributeOffset + uint32_t(part.attributes->VertexBytes());
						}
						result.textures.Bind(record, part.material);
						if (part.material.kind == NativeMaterials::Kind::Eye && source.kind != CharacterSurface::Kind::RigidMover) {
							// Posed vertex positions are already in world space.
							const auto toWorld = [&](std::array<float, 4>& center) {
								const auto local = center;
								for (uint32_t row = 0; row < 3; ++row) {
									const auto* r = part.sourcePose.data() + row * 4;
									center[row] = r[0]*local[0] + r[1]*local[1] + r[2]*local[2] + r[3];
								}
							};
							toWorld(record.pbrSubsurface);
							toWorld(record.pbrCoat);
						}
						if (record.materialIndex != UINT32_MAX && part.alphaTest && (record.flags & kGeometryHasUV)) {
							entry.alphaTest = 1u | (part.alphaComparison << 1u);
							entry.vertexAlpha = part.vertexAlpha ? 1u : 0u;
							entry.alphaThreshold = part.alphaThreshold;
							entry.materialAlpha = part.materialAlpha;
							result.alphaPaths.push_back(record.materialIndex);
						}
					}
				}
			}
			std::ranges::sort(result.parts, [](const auto& a, const auto& b) {
				return a.instance == b.instance ? a.firstPrimitive < b.firstPrimitive : a.instance < b.instance;
			});
			return result;
		}

		void WriteGeometryDescriptors(ID3D12Device* device, Frame& frame, const std::shared_ptr<const NativeGeometry::Publication>& geometry,
			NativeTextures::DiffuseSnapshot diffuse = {}, const std::shared_ptr<const CharacterCasterFrame>& characters = {},
			const DynamicBindings& dynamic = {})
		{
			const size_t staticCount = geometry ? geometry->buffers.size() : 0;
			const size_t bufferCount = staticCount + dynamic.buffers.size();
			const size_t geometryCount = std::max<size_t>(1, bufferCount);
			const size_t diffuseCount = std::max<size_t>(1, diffuse.size());
			if (geometryCount + diffuseCount + kImageUavCount > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)
				throw std::runtime_error("NativeGeometry descriptor heap capacity exceeded");
			D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
				frame.traversal ? uint32_t(kImageUavCount + geometryCount + diffuseCount) : 1u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
			// A new actor pose must not rewrite the unchanged static world descriptors.
			const bool reuseHeap = frame.descriptors && frame.descriptors->GetDesc().NumDescriptors >= heap.NumDescriptors;
			const bool sameStatic = frame.descriptorGeometry == geometry;
			const bool sameDynamic = sameStatic && !characters && !frame.dynamicDescriptors;
			const bool sameTextureSlots = reuseHeap && std::max<size_t>(1, frame.geometryBufferCount) == geometryCount;
			winrt::com_ptr<ID3D12DescriptorHeap> descriptors = reuseHeap ? frame.descriptors : nullptr;
			if (!descriptors) {
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(descriptors.put())));
				descriptors->SetName(L"NativeGeometry::VisibilityDescriptors");
			}
			auto handle = descriptors->GetCPUDescriptorHandleForHeapStart();
			D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = frame.format;
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			if (!reuseHeap)
				device->CreateUnorderedAccessView(frame.color->resource.get(), nullptr, &view, handle);
			if (frame.traversal) {
				const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				for (size_t i = 0; i < frame.guides.size(); ++i) {
					handle.ptr += step;
					if (!reuseHeap) {
						view.Format = kGuideFormats[i];
						device->CreateUnorderedAccessView(frame.guides[i].get(), nullptr, &view, handle);
					}
				}
				handle.ptr += RayRegeneration::TextureCount * step;
				D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
				raw.Format = DXGI_FORMAT_R32_TYPELESS;
				raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
				for (size_t i = 0; i < std::max<size_t>(1, bufferCount); ++i) {
					handle.ptr += step;
					if (reuseHeap && (i < staticCount ? sameStatic : sameDynamic))
						continue;
					auto* resource = i < staticCount ? geometry->buffers[i].get() :
						(i < bufferCount ? dynamic.buffers[i - staticCount] : nullptr);
					raw.Buffer.NumElements = resource ? uint32_t(resource->GetDesc().Width / sizeof(uint32_t)) : 1u;
					device->CreateShaderResourceView(resource, &raw, handle);
				}
				D3D12_SHADER_RESOURCE_VIEW_DESC colorView{};
				colorView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				colorView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				if (!sameTextureSlots || !frame.diffuseReady || frame.diffuseTextures != diffuse || frame.linearTextures != dynamic.textures.linear) {
					std::vector<uint32_t> ready(diffuseCount, 0u);
					for (size_t i = 0; i < diffuseCount; ++i) {
						handle.ptr += step;
						auto texture = i < diffuse.size() ? diffuse[i] : nullptr;
						const auto previous = i < frame.diffuseTextures.size() ? frame.diffuseTextures[i] : nullptr;
						if (sameTextureSlots && texture == previous && frame.linearTextures == dynamic.textures.linear &&
							i < std::max<size_t>(1, frame.diffuseTextures.size())) {
							ready[i] = texture ? 1u : 0u;
							continue;
						}
						if (texture && !SameDevice(texture->resource.get(), device)) {
							diffuse[i].reset();
							texture.reset();
						}
						ready[i] = texture ? 1u : 0u;
						const bool linear = i < dynamic.textures.linear.size() && dynamic.textures.linear[i];
						colorView.Format = texture ? (linear ? DirectX::MakeLinear(texture->format) : DirectX::MakeSRGB(texture->format)) :
							DXGI_FORMAT_R8G8B8A8_UNORM;
						colorView.Texture2D.MipLevels = texture ? texture->mips : 1;
						device->CreateShaderResourceView(texture ? texture->resource.get() : nullptr, &colorView, handle);
					}
					const auto bytes = uint64_t(ready.size()) * sizeof(uint32_t);
					if (!frame.diffuseReady || frame.diffuseReady->GetDesc().Width < bytes) {
						const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
						const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
						if (!allocation || allocation == UINT64_MAX || allocation > VideoMemoryBudget{}.Query(device, 0).effectiveBytes)
							throw std::runtime_error("Native diffuse readiness table exceeds memory budget");
						frame.diffuseReady = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, desc, D3D12_RESOURCE_STATE_GENERIC_READ);
					}
					Util::WriteNativeUpload(frame.diffuseReady.get(), ready.data(), size_t(bytes));
				}
			}
			if (!sameDynamic || frame.dynamicPartCount != dynamic.parts.size()) {
				frame.dynamicPartCount = 0;
				if (!dynamic.parts.empty()) {
					const uint64_t bytes = uint64_t(dynamic.parts.size()) * sizeof(NativeGeometry::DynamicPartRecord);
					if (!frame.dynamicPartTable || frame.dynamicPartTable->GetDesc().Width < bytes) {
						const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
						const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
						if (!allocation || allocation == UINT64_MAX || allocation > VideoMemoryBudget{}.Query(device, 0).effectiveBytes)
							throw std::runtime_error("Native dynamic part table exceeds memory budget");
						frame.dynamicPartTable = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, desc, D3D12_RESOURCE_STATE_GENERIC_READ);
					}
					Util::WriteNativeUpload(frame.dynamicPartTable.get(), dynamic.parts.data(), size_t(bytes));
					frame.dynamicPartCount = uint32_t(dynamic.parts.size());
				}
			}
			frame.geometryBufferCount = uint32_t(bufferCount);
			frame.descriptors = std::move(descriptors);
			frame.descriptorGeometry = geometry;
			frame.dynamicDescriptors = bool(characters);
			frame.diffuseTextures = std::move(diffuse);
			frame.linearTextures = dynamic.textures.linear;
		}

		std::shared_ptr<Frame> CreateFrame(const GraphicsBackend& backend, NativeComposite::Extent extent,
			DXGI_FORMAT format, bool traversal, uint64_t tracked)
		{
			auto* device = backend.d3d12Device.get();
			if (!extent.Valid() || extent.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || extent.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
				backend.commandQueue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT || !SameDevice(backend.commandQueue.get(), device))
				return {};
			D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ format };
			if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
				!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
				!(support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D))
				throw std::runtime_error("Native diagnostic target format has no typed UAV store");
			const auto textureDesc = CD3DX12_RESOURCE_DESC::Tex2D(format, extent.width, extent.height, 1, 1, 1, 0,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
			const auto visibilityDesc = CD3DX12_RESOURCE_DESC::Buffer(uint64_t(extent.width) * extent.height * kPrimaryVisibilityRecordBytes,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto colorBytes = device->GetResourceAllocationInfo(0, 1, &textureDesc).SizeInBytes;
			const auto visibilityBytes = traversal ? device->GetResourceAllocationInfo(0, 1, &visibilityDesc).SizeInBytes : 0;
			const auto allowance = VideoMemoryBudget{}.Query(device, tracked).effectiveBytes;
			if (!colorBytes || colorBytes == UINT64_MAX || visibilityBytes == UINT64_MAX ||
				colorBytes > allowance || visibilityBytes > allowance - colorBytes || tracked > allowance - colorBytes - visibilityBytes)
				return {};
			uint64_t guideBytes = 0;
			if (traversal) {
				for (const auto guideFormat : kGuideFormats) {
					const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(guideFormat, extent.width, extent.height, 1, 1, 1, 0,
						D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					const auto bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!bytes || bytes == UINT64_MAX || bytes > allowance - colorBytes - visibilityBytes - tracked - guideBytes)
						return {};
					guideBytes += bytes;
				}
			}
			auto frame = std::make_shared<Frame>();
			frame->extent = extent;
			frame->format = format;
			frame->traversal = traversal;
			frame->particleLoads = (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
			for (auto guideFormat : { DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8_UNORM }) {
				D3D12_FEATURE_DATA_FORMAT_SUPPORT guideSupport{ guideFormat };
				frame->particleLoads &= SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &guideSupport, sizeof(guideSupport))) &&
					(guideSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
			}
			frame->allocationBytes = colorBytes + visibilityBytes + guideBytes;
			D3D11_TEXTURE2D_DESC shared{};
			shared.Width = extent.width;
			shared.Height = extent.height;
			shared.MipLevels = shared.ArraySize = shared.SampleDesc.Count = 1;
			shared.Format = format;
			shared.Usage = D3D11_USAGE_DEFAULT;
			shared.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			frame->color = std::make_unique<WrappedResource>(shared, backend.d3d11Device.get(), device, "NativeVisibility::Diagnostic");
			winrt::com_ptr<ID3D11Resource> resource11;
			frame->color->srv->GetResource(resource11.put());
			DX::ThrowIfFailed(resource11->QueryInterface(IID_PPV_ARGS(frame->texture11.put())));
			if (traversal) {
				frame->visibility = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, visibilityDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				frame->constants = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD,
					CD3DX12_RESOURCE_DESC::Buffer(kConstantBytes), D3D12_RESOURCE_STATE_GENERIC_READ);
				for (size_t i = 0; i < frame->guides.size(); ++i) {
					const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(kGuideFormats[i], extent.width, extent.height, 1, 1, 1, 0,
						D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					frame->guides[i] = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_COMMON);
				}
			}
			WriteGeometryDescriptors(device, *frame, {});
			if (!traversal) {
				const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
				D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
				view.Format = format;
				view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(frame->clearDescriptors.put())));
				device->CreateUnorderedAccessView(frame->color->resource.get(), nullptr, &view, frame->clearDescriptors->GetCPUDescriptorHandleForHeapStart());
			}
			frame->ready.Create(device, backend.d3d11Device.get(), "NativeVisibility::Ready");
			frame->consumed.Create(device, backend.d3d11Device.get(), "NativeVisibility::Consumed");
			const auto queueType = backend.commandQueue->GetDesc().Type;
#ifdef TRACY_ENABLE
			if (traversal) {
				D3D12_QUERY_HEAP_DESC timing{};
				timing.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
				timing.Count = 4;
				if (SUCCEEDED(backend.commandQueue->GetTimestampFrequency(&frame->timestampFrequency)) && frame->timestampFrequency &&
					SUCCEEDED(device->CreateQueryHeap(&timing, IID_PPV_ARGS(frame->timestamps.put())))) {
					const auto desc = CD3DX12_RESOURCE_DESC::Buffer(timing.Count * sizeof(uint64_t));
					const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
					if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
						D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(frame->timestampReadback.put()))))
						frame->timestamps = nullptr;
					else {
						frame->timestamps->SetName(L"NativeVisibility::Timestamps");
						frame->timestampReadback->SetName(L"NativeVisibility::TimingReadback");
					}
				}
			}
#endif
			DX::ThrowIfFailed(device->CreateCommandAllocator(queueType, IID_PPV_ARGS(frame->allocator.put())));
			DX::ThrowIfFailed(device->CreateCommandList(0, queueType, frame->allocator.get(), nullptr, IID_PPV_ARGS(frame->commands.put())));
			DX::ThrowIfFailed(frame->commands->Close());
			return frame;
		}
	}

	struct PrimaryVisibility::State
	{
		GraphicsBackend backend;
		std::shared_ptr<Pipeline> pipeline;
		std::shared_ptr<RadianceHistory> radiance;
		winrt::com_ptr<ID3D12Resource> exposure;
		std::optional<NativeComposite::FrameIdentity> exposureIdentity;
		std::array<std::shared_ptr<Frame>, 2> slots;
		std::mutex mutex;
		std::optional<NativeComposite::Output> mailbox;
		uint32_t mailboxMode = 0;
		std::weak_ptr<const TopLevel> offeredScene;
		std::weak_ptr<const CharacterCasterFrame> offeredCharacters;
		std::shared_ptr<const CharacterCasterFrame> temporalCurrent, temporalPrevious;
		std::optional<NativeComposite::FrameIdentity> temporalIdentity;
		uint64_t offeredSceneValue = 0, offeredCharacterValue = 0, offeredLightRevision = 0;
		NativeRays::LightingInputs offeredLighting;
		std::weak_ptr<const NativeLLF::Frame> lightInventory;
		NativeRays::LightGrid lightGrid;
		uint64_t lightGridSerial = 0;
		bool lightInventoryPresent = false;
		std::atomic<bool> busy{ false };
		bool warned = false, pipelineUnavailable = false, retrySlot = false;
		std::atomic<uint64_t> dispatched{ 0 }, clears{ 0 }, published{ 0 }, consumed{ 0 }, stale{ 0 }, busySkipped{ 0 }, rejected{ 0 }, unavailable{ 0 }, slotDeferred{ 0 }, failures{ 0 }, deviceMismatch{ 0 }, lateDiagnostic{ 0 };
		std::atomic<uint64_t> lastRevision{ 0 }, lastBytes{ 0 }, budgetAvailable{ 0 };
		std::atomic<uint32_t> lastWidth{ 0 }, lastHeight{ 0 }, lastDomains{ 0 };
		std::atomic<double> lastGpuMs{ 0.0 };
		std::atomic<bool> timingValid{ false }, amdCacheActive{ false };
		std::atomic<uint32_t> activeSamplingLayout{ 0 }, amdRayRegenerationMask{ 0 };
		std::atomic<uint32_t> amdCacheFrames{ 0 };

		explicit State(const GraphicsBackend& value) : backend(value) {}
		~State()
		{
			for (auto& slot : slots) {
				if (slot && slot->readyValue && !GpuFenceRetired(slot->ready.fence12.get(), slot->readyValue)) {
					const auto dependency = FencePoint(slot->ready.fence12.get(), slot->readyValue);
					RetireAfterFences(std::move(slot), backend.d3d12Device, { dependency });
				}
			}
		}

		uint64_t TrackedBytes() const
		{
			uint64_t bytes = radiance ? radiance->bytes : 0;
			const RadianceHistory* counted = nullptr;
			for (const auto& slot : slots) {
				if (!slot)
					continue;
				bytes += slot->allocationBytes;
				if (slot->radiance && slot->radiance != radiance && slot->radiance.get() != counted) {
					bytes += slot->radiance->bytes;
					counted = slot->radiance.get();
				}
			}
			return bytes;
		}

		void Run(const NativeCameraSnapshot& camera, std::shared_ptr<const TopLevel> scene,
			std::shared_ptr<const CharacterCasterFrame> characters, DXGI_FORMAT format, uint32_t mode,
			const NativeTextures::DiffuseResolver& resolveDiffuse, const NativeRays::LightingInputs& lighting)
		{
			ZoneScopedN("NativeVisibility::Record");
			struct Finish {
				std::atomic<bool>& flag;
				~Finish() { flag.store(false, std::memory_order_release); flag.notify_all(); }
			} finish{ busy };
			retrySlot = false;
			std::shared_ptr<Frame>* attempted = nullptr;
			try {
				const bool requestedTraversal = mode != kPrimaryDiagnosticClear;
				const std::weak_ptr<const TopLevel> sceneInput = scene;
				const std::weak_ptr<const CharacterCasterFrame> characterInput = characters;
				const auto sceneValue = scene ? scene->producerValue : 0;
				const auto characterValue = characters ? characters->readyValue : 0;
				// Keep the previous submitted image until consumption or replacement.
				auto* device = backend.d3d12Device.get();
				if (FAILED(device->GetDeviceRemovedReason()))
					return;
				if (scene && scene->acceleration && !SameDevice(scene->acceleration.get(), device)) {
					++deviceMismatch;
					scene.reset();
				}
				if (characters && characters->acceleration && !SameDevice(characters->acceleration.get(), device)) {
					++deviceMismatch;
					characters.reset();
				}
				if (scene && (!scene->acceleration || !scene->inputs || !scene->producerFence ||
					!FenceValueCompleted(true, scene->producerFence->GetCompletedValue(), scene->producerValue)))
					scene.reset();
				if (characters && (!characters->Submitted(camera.identity.frame, characters->scope) ||
					characters->surfaces.empty() || (scene && characters->scope != scene->scope)))
					characters.reset();
				// Missing scene data is an explicit native diagnostic image, not raster fallback.
				const bool traversal = requestedTraversal && !pipelineUnavailable && (scene || characters);
				if (requestedTraversal && !traversal)
					++unavailable;
				std::shared_ptr<Frame>* available = nullptr;
				for (auto& slot : slots) {
					if (slot && slot->readyValue == UINT64_MAX && !GpuDeviceRemoved(device)) {
						const auto rescue = slot->ready.Next();
						if (SUCCEEDED(backend.commandQueue->Signal(slot->ready.fence12.get(), rescue)))
							slot->readyValue = rescue;
					}
					// The compositor needs only the color image. Release actor/BLAS ownership as soon
					// as the DXR producer retires, even when DX11 still owns the output slot.
					if (slot && GpuFenceRetired(slot->ready.fence12.get(), slot->readyValue)) {
						slot->characters.reset();
						slot->previousCharacters.reset();
						slot->radiance.reset();
					}
#ifdef TRACY_ENABLE
					if (slot && slot->timingPending && slot->readyValue &&
						FenceValueCompleted(true, slot->ready.fence12->GetCompletedValue(), slot->readyValue)) {
						const D3D12_RANGE read{ 0, 4 * sizeof(uint64_t) };
						const D3D12_RANGE written{};
						void* mapped = nullptr;
						if (SUCCEEDED(slot->timestampReadback->Map(0, &read, &mapped))) {
							const auto* ticks = static_cast<const uint64_t*>(mapped);
							timingValid.store(false, std::memory_order_relaxed);
							if (ticks[1] >= ticks[0] && ticks[2] <= ticks[0] && ticks[3] >= ticks[1]) {
								TracyPlot("NativeVisibility.commandListGpuMs", double(ticks[3] - ticks[2]) * 1000.0 / double(slot->timestampFrequency));
								const double ms = double(ticks[1] - ticks[0]) * 1000.0 / double(slot->timestampFrequency);
								lastGpuMs.store(ms, std::memory_order_relaxed);
								timingValid.store(true, std::memory_order_release);
								TracyPlot("NativeVisibility.gpuMs", ms);
							}
							slot->timestampReadback->Unmap(0, &written);
						}
						slot->timingPending = false;
					}
#endif
					if (!slot || (slot.use_count() == 1 && GpuFenceRetired(slot->ready.fence12.get(), slot->readyValue))) {
						if (!available || (slot && slot->extent == camera.renderExtent && slot->format == format && slot->traversal == traversal))
							available = &slot;
					}
				}
				if (!available) {
					retrySlot = true;
					++slotDeferred;
					return;
				}
				attempted = available;
				auto& frame = *available;
				if (!frame || frame->extent != camera.renderExtent || frame->format != format || frame->traversal != traversal) {
					frame.reset();
					if (radiance && radiance->extent != camera.renderExtent)
						radiance.reset();
					frame = CreateFrame(backend, camera.renderExtent, format, traversal, TrackedBytes());
					if (!frame) {
						++slotDeferred;
						return;
					}
				}
				if (traversal && !pipeline) {
					try {
						winrt::com_ptr<ID3D12Device5> dxr;
						DX::ThrowIfFailed(device->QueryInterface(IID_PPV_ARGS(dxr.put())));
						pipeline = std::make_shared<Pipeline>(dxr.get());
					} catch (...) {
						pipelineUnavailable = true; // Retry only after explicit diagnostic/session reset.
						throw;
					}
				}
				frame->readyValue = 0; // Slot ownership and prior producer completion were checked above.
				frame->scene = traversal ? std::move(scene) : nullptr;
				frame->characters = traversal ? std::move(characters) : nullptr;
				const auto geometry = frame->scene ? frame->scene->renderGeometry : nullptr;
				if (!temporalIdentity || *temporalIdentity != camera.identity) {
					const bool continuous = temporalIdentity && temporalIdentity->generation == camera.identity.generation &&
						camera.identity.frame - temporalIdentity->frame == 1u && camera.historyValid;
					temporalPrevious = continuous ? std::move(temporalCurrent) : nullptr;
					temporalIdentity = camera.identity;
				}
				frame->previousCharacters = camera.historyValid ? temporalPrevious : nullptr;
				auto dynamicBindings = CollectDynamicBindings(geometry.get(), frame->characters.get(), frame->previousCharacters.get());
				std::array<uint32_t, 8> winterIndices;
				winterIndices.fill(UINT32_MAX);
				if (traversal && mode == kPrimaryRendered && lighting.winter.options[2] > 0.0f) {
					dynamicBindings.textures.IndexExisting();
					for (size_t i = 0; i < lighting.winter.textures.size(); ++i)
						winterIndices[i] = dynamicBindings.textures.Add(lighting.winter.textures[i], i != 0 && i != 3);
				}
				std::vector<std::array<uint32_t, 2>> particleTextures;
				if (frame->particleLoads && lighting.particles) {
					dynamicBindings.textures.IndexExisting();
					for (const auto& emitter : lighting.particles->emitters)
						particleTextures.push_back({ dynamicBindings.textures.Add(emitter.texture, emitter.paletteFlags != 0),
							dynamicBindings.textures.Add(emitter.palette, false) });
				}
				NativeTextures::DiffuseSnapshot diffuse;
				if (resolveDiffuse && !dynamicBindings.textures.paths.empty()) {
					const auto scope = frame->scene ? frame->scene->scope : frame->characters->scope;
					if (mode >= kPrimaryRendered)
						diffuse = resolveDiffuse(dynamicBindings.textures.paths, scope);
					else if (mode == kPrimaryDiagnosticTextured) {
						auto paths = dynamicBindings.textures.paths;
						for (size_t i = 0; i < paths.size(); ++i)
							if (dynamicBindings.textures.linear[i])
								paths[i].clear();
						diffuse = resolveDiffuse(paths, scope);
					}
					else if (!dynamicBindings.alphaPaths.empty()) {
						// Keep descriptor indices stable without requesting unrelated diffuse textures.
						std::vector<std::string> coveragePaths(dynamicBindings.textures.paths.size());
						for (const auto index : dynamicBindings.alphaPaths)
							coveragePaths[index] = dynamicBindings.textures.paths[index];
						diffuse = resolveDiffuse(coveragePaths, scope);
					}
				}
				if (frame->descriptorGeometry != geometry || frame->dynamicDescriptors || frame->characters || frame->diffuseTextures != diffuse || frame->linearTextures != dynamicBindings.textures.linear)
					WriteGeometryDescriptors(device, *frame, geometry, std::move(diffuse), frame->characters, dynamicBindings);
				frame->radiance.reset();
				frame->exposure = nullptr;
				const bool requestedExposure = traversal && mode == kPrimaryRendered && lighting.eyeAdaptation;
				if (requestedExposure) {
					D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ format };
					if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
						(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD)) {
						try {
							if (!exposure) {
								exposure = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
									CD3DX12_RESOURCE_DESC::Buffer(256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
									D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeComposite::EyeAdaptation");
								exposureIdentity.reset();
							}
							frame->exposure = exposure;
						} catch (const std::exception&) {
							exposureIdentity.reset();
						}
					}
				}
				if (!frame->exposure) exposureIdentity.reset();
				const bool repeatExposure = frame->exposure && exposureIdentity && *exposureIdentity == camera.identity;
				const bool exposureContinuous = frame->exposure && exposureIdentity && camera.historyValid &&
					exposureIdentity->generation == camera.identity.generation && camera.identity.frame - exposureIdentity->frame == 1u;
				if (traversal && mode == kPrimaryRendered) {
					if (!radiance || radiance->extent != camera.renderExtent || radiance->cacheRequested != lighting.radianceCache || radiance->layoutKey != lighting.sampling.PackLayout() || radiance->regenerationRequested != lighting.amdRayRegeneration || radiance->filterEnabled != lighting.nativeReconstruction || radiance->rayTuning != lighting.rayTuning || radiance->cacheTuning != lighting.cacheTuning) {
						radiance.reset();
						const auto tracked = TrackedBytes();
						try {
							radiance = CreateRadianceHistory(device, camera.renderExtent, tracked, lighting.radianceCache, lighting.sampling, lighting.amdRayRegeneration, lighting.nativeReconstruction, lighting.rayTuning, lighting.cacheTuning);
						} catch (const std::exception&) {
							// Raw native lighting remains available under memory pressure.
						}
					}
					frame->radiance = radiance;
					if (radiance && (!radiance->identity || *radiance->identity != camera.identity)) {
						const auto frameScope = frame->scene ? frame->scene->scope : (frame->characters ? frame->characters->scope : 0u);
						radiance->previousValid = radiance->valid && radiance->identity && radiance->scope == frameScope && radiance->transportTuning == lighting.transportTuning &&
							radiance->samplingKey == (lighting.sampling.Pack() | (uint32_t(lighting.radianceCache) << 16)) &&
							NativeRays::ConsecutiveRadianceFrame(radiance->identity->frame, radiance->identity->generation,
								camera.identity.frame, camera.identity.generation, camera.historyValid);
						const auto geometryRevision = frame->scene ? frame->scene->geometryRevision : 0ull;
						radiance->cachePreviousValid = radiance->previousValid && radiance->geometryRevision == geometryRevision;
						if (!radiance->previousValid)
							radiance->cacheInitialized = false;
						radiance->geometryRevision = geometryRevision;
						radiance->samplingKey = lighting.sampling.Pack() | (uint32_t(lighting.radianceCache) << 16);
						radiance->transportTuning = lighting.transportTuning;
						radiance->scope = frameScope;
						radiance->current ^= 1u;
						radiance->identity = camera.identity;
						radiance->valid = false;
					}
				} else if (radiance) {
					radiance->valid = radiance->previousValid = radiance->cachePreviousValid = false;
				}
				if (traversal) {
					auto handle = frame->descriptors->GetCPUDescriptorHandleForHeapStart();
					const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
					handle.ptr += kBaseImageUavCount * step;
					for (uint32_t i = 0; i < RayRegeneration::TextureCount; ++i) {
						D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
						view.Format = RayRegeneration::Format(i);
						view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
						auto* texture = frame->radiance && frame->radiance->regeneration ?
							frame->radiance->regeneration->textures[i].get() : nullptr;
						device->CreateUnorderedAccessView(texture, nullptr, &view, handle);
						handle.ptr += step;
					}
				}
				frame->pipeline = traversal ? pipeline : nullptr;
				DX::ThrowIfFailed(frame->allocator->Reset());
				DX::ThrowIfFailed(frame->commands->Reset(frame->allocator.get(), nullptr));
				auto* commands = frame->commands.get();
#ifdef TRACY_ENABLE
				if (traversal && frame->timestamps)
					commands->EndQuery(frame->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);
#endif
				auto* color = frame->color->resource.get();
				ID3D12DescriptorHeap* heaps[]{ frame->descriptors.get() };
				commands->SetDescriptorHeaps(1, heaps);
				const auto start = CD3DX12_RESOURCE_BARRIER::Transition(color, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				commands->ResourceBarrier(1, &start);
				const auto gpu = frame->descriptors->GetGPUDescriptorHandleForHeapStart();
				if (traversal) {
					for (const auto& guide : frame->guides) {
						const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(guide.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
						commands->ResourceBarrier(1, &barrier);
					}
					Constants constants{ camera.inverseProjection.Transpose(), camera.inverseView.Transpose(),
						float4(camera.entry.posAdjust.x, camera.entry.posAdjust.y, camera.entry.posAdjust.z, 0),
						camera.renderExtent.width, camera.renderExtent.height, ProjectionMode(camera.inverseProjection.Transpose()), mode, camera.entry.viewData.viewProjMat.Transpose(),
						(frame->scene ? kPrimaryStaticScene : 0u) | (frame->characters ? kPrimaryDynamicScene : 0u),
						geometry ? geometry->surfaces : 0u, uint32_t(frame->diffuseTextures.size()),
						frame->geometryBufferCount, frame->dynamicPartCount, {},
						camera.entry.viewData.viewProjMatrixUnjittered.Transpose(),
						camera.entry.viewData.previousViewProjMatrixUnjittered.Transpose(),
						float4(camera.entry.previousPosAdjust.x, camera.entry.previousPosAdjust.y, camera.entry.previousPosAdjust.z, 0),
						(camera.historyValid ? 1u : 0u) | (camera.reversedDepth ? 2u : 0u) };
					constants.guidePadding[0] = camera.identity.frame;
					constants.guidePadding[1] = lighting.sampling.Pack();
					constants.rayTuning = lighting.rayTuning;
					constants.transportTuning = lighting.transportTuning;
					std::copy_n(lighting.exposureTuning.begin(), 4, constants.exposureSettings.begin());
					constants.exposureTemporal = { lighting.exposureTuning[4], std::clamp(camera.temporal.frameTimeMs * 0.001f, 0.f, 0.25f),
						exposureContinuous ? 1.f : 0.f, 0.f };
					std::copy_n(lighting.cacheTuning.begin(), 4, constants.cacheTuning.begin());
					activeSamplingLayout.store(0, std::memory_order_relaxed);
					if (frame->radiance) {
						if (frame->radiance->scratch) {
							constants.guideFlags |= kNativeReconstruct;
							if (lighting.nativeReconstruction)
								constants.guideFlags |= kNativeFilterEnabled;
							constants.guidePadding[2] = lighting.sampling.PackLayout();
							activeSamplingLayout.store(constants.guidePadding[2], std::memory_order_relaxed);
							if (frame->radiance->previousValid && camera.historyValid)
								constants.guideFlags |= kNativeRadianceHistoryValid;
						}
						if (auto* amd = frame->radiance->amdCache.get(); amd && !amd->failed) {
							amd->SetOrigin(camera.entry.posAdjust.x, camera.entry.posAdjust.y, camera.entry.posAdjust.z,
								frame->radiance->scope, camera.identity.generation, !camera.historyValid, lighting.cacheTuning[5]);
							constants.amdCacheOrigin = amd->origin;
							constants.guideFlags |= kNativeAmdCacheEnabled;
							if (amd->frames >= uint32_t(lighting.cacheTuning[4]))
								constants.guideFlags |= kNativeAmdCachePredict;
						}
						if (lighting.UsesSpatialCache() && frame->radiance->cache[0] && frame->radiance->cache[1]) {
							constants.guideFlags |= kNativeCacheEnabled;
							if (frame->radiance->cacheInitialized && frame->radiance->cachePreviousValid && camera.historyValid)
								constants.guideFlags |= kNativeCachePreviousValid;
						}
					}
					constants.sunDirection = lighting.sunDirection;
					constants.sunColor = lighting.sunColor;
					constants.ambient = lighting.ambient;
					constants.ambientX = lighting.ambientX;
					constants.ambientY = lighting.ambientY;
					constants.ambientZ = lighting.ambientZ;
					constants.skySunColor = lighting.skySunColor;
					constants.skyUpper = lighting.skyUpper;
					constants.skyLower = lighting.skyLower;
					constants.skyHorizon = lighting.skyHorizon;
					constants.fogNearColor = lighting.fogNearColor;
					constants.fogFarColor = lighting.fogFarColor;
					constants.fogParameters = lighting.fogParameters;
					constants.surfaceEnvironment = lighting.surfaceEnvironment;
					constants.winterAngles = lighting.winter.angles;
					constants.winterClimate = lighting.winter.climate;
					constants.winterMap = lighting.winter.mapTransform;
					constants.winterMainTint = lighting.winter.mainTint;
					constants.winterAltTint = lighting.winter.altTint;
					constants.winterOptions = lighting.winter.options;
					constants.winterTextureIndices = winterIndices;
					if (!lightGridSerial || lightInventoryPresent != bool(lighting.inventory) || lightInventory.lock() != lighting.inventory) {
						lightGrid = NativeRays::BuildLightPublication(lighting);
						lightInventory = lighting.inventory;
						lightInventoryPresent = bool(lighting.inventory);
						++lightGridSerial;
					}
					if (frame->lightGridSerial != lightGridSerial || !particleTextures.empty()) {
						std::vector<uint32_t> compositeWords;
						if (!particleTextures.empty()) {
							compositeWords = lightGrid.words;
							AppendParticles(compositeWords, constants, *lighting.particles, particleTextures);
						}
						const auto& words = !particleTextures.empty() ? compositeWords : lightGrid.words;
						const auto lightBytes = uint64_t(words.size()) * sizeof(uint32_t);
						if (!frame->lightingGrid || frame->lightingGrid->GetDesc().Width < lightBytes)
							frame->lightingGrid = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD,
								CD3DX12_RESOURCE_DESC::Buffer(lightBytes), D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeRays::LightGrid");
						Util::WriteNativeUpload(frame->lightingGrid.get(), words.data(), size_t(lightBytes));
						frame->lightGridSerial = lightGridSerial;
						TracyPlot("NativeRays.ClusteredLights", int64_t(lightGrid.lights));
						TracyPlot("NativeRays.ClusterOverflow", int64_t(lightGrid.overflow));
					}
					Util::WriteNativeUpload(frame->constants.get(), &constants, sizeof(constants));
					const auto history = frame->radiance;
					auto* amd = history && history->amdCache && !history->amdCache->failed ? history->amdCache.get() : nullptr;
					const auto bindRays = [&] {
						commands->SetDescriptorHeaps(1, heaps);
						commands->SetComputeRootSignature(pipeline->root.get());
						commands->SetComputeRoot32BitConstant(22, 0, 0);
						commands->SetComputeRootConstantBufferView(0, frame->constants->GetGPUVirtualAddress());
						const auto staticAddress = frame->scene ? frame->scene->acceleration->GetGPUVirtualAddress() : 0;
						const auto dynamicAddress = frame->characters ? frame->characters->acceleration->GetGPUVirtualAddress() : 0;
						// Bind a valid TLAS in each slot; the domain flags forbid traversing an absent one.
						commands->SetComputeRootShaderResourceView(1, staticAddress ? staticAddress : dynamicAddress);
						commands->SetComputeRootShaderResourceView(4, dynamicAddress ? dynamicAddress : staticAddress);
						commands->SetComputeRootShaderResourceView(5, geometry ? geometry->table->GetGPUVirtualAddress() : frame->constants->GetGPUVirtualAddress());
						auto geometryHandle = gpu;
						geometryHandle.ptr += kImageUavCount * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
						commands->SetComputeRootDescriptorTable(6, geometryHandle);
						auto diffuseHandle = geometryHandle;
						diffuseHandle.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) *
							std::max<size_t>(1, frame->geometryBufferCount);
						commands->SetComputeRootDescriptorTable(7, diffuseHandle);
						commands->SetComputeRootShaderResourceView(8, frame->diffuseReady->GetGPUVirtualAddress());
						commands->SetComputeRootShaderResourceView(9, frame->dynamicPartCount ? frame->dynamicPartTable->GetGPUVirtualAddress() : frame->constants->GetGPUVirtualAddress());
						commands->SetComputeRootShaderResourceView(10, frame->lightingGrid->GetGPUVirtualAddress());
						commands->SetComputeRootUnorderedAccessView(2, frame->visibility->GetGPUVirtualAddress());
						commands->SetComputeRootDescriptorTable(3, gpu);
						const auto fallback = frame->visibility->GetGPUVirtualAddress();
						commands->SetComputeRootUnorderedAccessView(23, frame->exposure ? frame->exposure->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(11, history && history->scratch ? history->scratch->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(12, history && history->scratch ? history->history[history->current ^ 1u]->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(13, history && history->scratch ? history->history[history->current]->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(14, history && history->cache[0] ?
							history->cache[history->current ^ 1u]->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(15, history && history->cache[0] ?
							history->cache[history->current]->GetGPUVirtualAddress() : fallback);
						for (uint32_t i = 0; i < NativeRays::AmdRadianceCache::Count; ++i)
							commands->SetComputeRootUnorderedAccessView(16 + i, amd ? amd->buffers[i]->GetGPUVirtualAddress() : fallback);
					};
					bindRays();
					auto* rr = history && history->regeneration ? history->regeneration.get() : nullptr;
					const uint32_t rrMask = rr ? rr->ActiveMask() : 0u;
					commands->SetComputeRoot32BitConstant(22, rrMask, 0);
					amdRayRegenerationMask.store(0, std::memory_order_relaxed);
					amdCacheActive.store(false, std::memory_order_relaxed);
					amdCacheFrames.store(amd ? amd->frames : 0u, std::memory_order_relaxed);
					if (history) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
					}

#ifdef TRACY_ENABLE
					if (frame->timestamps)
						commands->EndQuery(frame->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
#endif
					if (lighting.UsesSpatialCache() && history && history->cache[0] && !history->cacheInitialized) {
						constexpr uint32_t clearWidth = 256u;
						static_assert(kNativeCacheEntries % clearWidth == 0u);
						pipeline->Dispatch(commands, clearWidth, kNativeCacheEntries / clearWidth, PrimaryPass::CacheClear);
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
					}
					if (amd) {
						pipeline->Dispatch(commands, 1, 1, PrimaryPass::AmdCacheClear);
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
					}
					pipeline->Dispatch(commands, camera.renderExtent.width, camera.renderExtent.height);
					if (amd) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
						const bool dispatchedCache = amd->Dispatch(commands);
						if (!dispatchedCache)
							logger::warn("[NativeRays] AMD radiance cache dispatch failed; recovering native samples");
						commands->ResourceBarrier(1, &ordered);
						bindRays(); // FidelityFX owns command-list state during dispatch.
						amdCacheActive.store(dispatchedCache, std::memory_order_relaxed);
						amdCacheFrames.store(amd->frames, std::memory_order_relaxed);
						if ((constants.guideFlags & kNativeAmdCachePredict) != 0u) {
							pipeline->Dispatch(commands, camera.renderExtent.width, camera.renderExtent.height,
								dispatchedCache ? PrimaryPass::AmdCacheApply : PrimaryPass::AmdCacheRecover);
							commands->ResourceBarrier(1, &ordered);
						}
					}
					uint32_t rrSuccess = 0;
					if (rrMask) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
						commands->SetComputeRoot32BitConstant(22, rrMask, 0);
						pipeline->Dispatch(commands, camera.renderExtent.width, camera.renderExtent.height, PrimaryPass::RayRegenerationPack);
						commands->ResourceBarrier(1, &ordered);
						const auto& p = camera.entry.posAdjust;
						const auto& previous = camera.entry.previousPosAdjust;
						rrSuccess = rr->Dispatch(commands, camera.identity.frame, !history->previousValid,
							camera.temporal.jitterX, camera.temporal.jitterY,
							{ previous.x - p.x, previous.y - p.y, previous.z - p.z },
							&camera.entry.viewData.viewMat, &camera.unjitteredProjection);
						commands->ResourceBarrier(1, &ordered);
						bindRays();
						amdRayRegenerationMask.store(rrSuccess, std::memory_order_relaxed);
					}
					if (history && history->scratch) {
						commands->SetComputeRoot32BitConstant(22, rrSuccess, 0);
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
						pipeline->Dispatch(commands, camera.renderExtent.width, camera.renderExtent.height, PrimaryPass::Reconstruction);
					}
					if (constants.padding[2]) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
						pipeline->Dispatch(commands, camera.renderExtent.width, camera.renderExtent.height, PrimaryPass::Particles);
					}
					if (frame->exposure) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
						if (!repeatExposure) {
							pipeline->Dispatch(commands, 1, 1, PrimaryPass::MeterExposure);
							commands->ResourceBarrier(1, &ordered);
						}
						pipeline->Dispatch(commands, camera.renderExtent.width, camera.renderExtent.height, PrimaryPass::ApplyExposure);
					}
#ifdef TRACY_ENABLE
					if (frame->timestamps) {
						commands->EndQuery(frame->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
					}
#endif
					const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(frame->visibility.get());
					commands->ResourceBarrier(1, &barrier);
					for (const auto& guide : frame->guides) {
						const auto finished = CD3DX12_RESOURCE_BARRIER::Transition(guide.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
						commands->ResourceBarrier(1, &finished);
					}
				} else {
					const float clear[]{ requestedTraversal ? 1.0f : 0.15f, requestedTraversal ? 0.0f : 0.35f, requestedTraversal ? 1.0f : 0.70f, 1.0f };
					commands->ClearUnorderedAccessViewFloat(gpu, frame->clearDescriptors->GetCPUDescriptorHandleForHeapStart(),
						color, clear, 0, nullptr);
				}
				const auto end = CD3DX12_RESOURCE_BARRIER::Transition(color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				commands->ResourceBarrier(1, &end);
#ifdef TRACY_ENABLE
				if (traversal && frame->timestamps) {
					commands->EndQuery(frame->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 3);
					commands->ResolveQueryData(frame->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 4, frame->timestampReadback.get(), 0);
				}
#endif
				DX::ThrowIfFailed(commands->Close());
				const auto ready = frame->ready.Next();
				const auto consumerFenceValue = frame->consumed.Next();
				if (frame->previousCharacters) {
					const auto& previous = *frame->previousCharacters;
					if (previous.readyFence) {
						const auto completed = previous.readyFence->GetCompletedValue();
						if (completed == UINT64_MAX)
							throw std::runtime_error("Native previous dynamic scene fence removed");
						if (completed < previous.readyValue)
							DX::ThrowIfFailed(backend.commandQueue->Wait(previous.readyFence.get(), previous.readyValue));
					}
				}
				if (frame->characters) {
					const auto& dynamic = *frame->characters;
					const auto completed = dynamic.readyFence->GetCompletedValue();
					if (completed == UINT64_MAX)
						throw std::runtime_error("Native dynamic scene fence removed");
					if (completed < dynamic.readyValue)
						DX::ThrowIfFailed(backend.commandQueue->Wait(dynamic.readyFence.get(), dynamic.readyValue));
				}
				ID3D12CommandList* lists[]{ commands };
				frame->readyValue = UINT64_MAX; // Submission owns the slot even if its following signal fails.
				backend.commandQueue->ExecuteCommandLists(1, lists);
				DX::ThrowIfFailed(backend.commandQueue->Signal(frame->ready.fence12.get(), ready));
				frame->readyValue = ready;
				if (frame->exposure) exposureIdentity = camera.identity;
				if (frame->radiance) {
					frame->radiance->valid = true;
					frame->radiance->cacheInitialized = lighting.UsesSpatialCache() && bool(frame->radiance->cache[0]);
				}
#ifdef TRACY_ENABLE
				frame->timingPending = traversal && bool(frame->timestamps);
#endif
				if (traversal)
					++dispatched;
				else
					++clears;
				lastRevision.store(camera.revision, std::memory_order_relaxed);
				lastWidth.store(camera.renderExtent.width, std::memory_order_relaxed);
				lastHeight.store(camera.renderExtent.height, std::memory_order_relaxed);
				lastDomains.store((frame->scene ? kPrimaryStaticScene : 0u) | (frame->characters ? kPrimaryDynamicScene : 0u), std::memory_order_relaxed);
				lastBytes.store(TrackedBytes(), std::memory_order_relaxed);
				TracyPlot("NativeRays.ReconstructionBytes", int64_t(radiance ? radiance->bytes - radiance->cacheBytes : 0));
				TracyPlot("NativeRays.SpatialCacheBytes", int64_t(radiance ? radiance->cacheBytes : 0));
				budgetAvailable.store(VideoMemoryBudget{}.Query(device, 0).effectiveBytes, std::memory_order_relaxed);
				NativeComposite::Output output;
				output.identity = camera.identity;
				output.extent = camera.renderExtent;
				output.format = format;
				output.resource = frame->texture11;
				output.fence = frame->ready.fence11;
				output.fenceValue = ready;
				output.lifetime = frame;
				output.cameraRevision = camera.revision;
				output.diagnosticOnly = true;
				output.nativeColor = frame->color->resource;
				output.nativeReady = frame->ready.fence12;
				if (traversal) {
					auto& inputs = output.upscale.emplace();
					inputs.resources[0] = frame->color->resource;
					for (size_t i = 0; i < frame->guides.size(); ++i)
						inputs.resources[i + 1] = frame->guides[i];
					inputs.ready = frame->ready.fence12;
					inputs.resetHistory = !camera.historyValid;
					inputs.temporal = camera.temporal;
					inputs.eyeAdapted = bool(frame->exposure);
					if (inputs.eyeAdapted) inputs.temporal.preExposure = 1.f;
				}
				output.consumerFence11 = frame->consumed.fence11;
				output.consumerFence12 = frame->consumed.fence12;
				output.consumerFenceValue = consumerFenceValue;
				TracyPlot("NativeVisibility.dispatchPixels", int64_t(traversal ? uint64_t(camera.renderExtent.width) * camera.renderExtent.height : 0));
				TracyPlot("NativeVisibility.slotBytes", int64_t(frame->allocationBytes));
				std::scoped_lock lock(mutex);
				temporalCurrent = frame->characters;
				mailbox = std::move(output);
				mailboxMode = mode;
				offeredScene = sceneInput;
				offeredCharacters = characterInput;
				offeredSceneValue = sceneValue;
				offeredCharacterValue = characterValue;
				offeredLightRevision = lighting.inventory ? lighting.inventory->revision : 0;
				offeredLighting = lighting;
				offeredLighting.inventory.reset();
				++published;
				if (const auto scheduler = DX12::PeekTaskScheduler())
					scheduler->RecordPublication(DX12::TaskLane::SurfaceVisibility);
			} catch (const std::exception& error) {
				// A failed recording can leave a command list open. Discard only an unsubmitted slot.
				if (attempted && *attempted && !(*attempted)->readyValue)
					attempted->reset();
				++failures;
				if (!warned) {
					logger::warn("[NativeVisibility] Diagnostic preparation failed: {}", error.what());
					warned = true;
				}
			}
		}
	};

	void PrimaryVisibility::Offer(const GraphicsBackend& backend, std::shared_ptr<const NativeCameraSnapshot> camera,
		std::shared_ptr<const TopLevel> scene, std::shared_ptr<const CharacterCasterFrame> characters,
		DXGI_FORMAT format, uint32_t mode, NativeTextures::DiffuseResolver diffuse, bool required, NativeRays::LightingInputs lighting)
	{
		if (!camera || !camera->renderExtent.Valid() || mode == kPrimaryDiagnosticOff || mode > kPrimaryDiagnosticLayers || format == DXGI_FORMAT_UNKNOWN ||
			!backend.commandQueue || !backend.d3d12Device || !backend.d3d11Device)
			return;
		if (!required && mode != kPrimaryDiagnosticClear && !scene && !characters)
			return;
		auto current = state.load(std::memory_order_acquire);
		if (!current) {
			current = std::make_shared<State>(backend);
			state.store(current, std::memory_order_release);
		}
		// Early offers overlap engine rendering. The final offer is mandatory and waits only
		// for CPU submission; NC supplies the GPU-side producer fence dependency.
		const auto matches = [&] {
			return current->mailbox && current->mailboxMode == mode &&
				NativeComposite::MatchesDiagnostic(current->mailbox->identity, current->mailbox->cameraRevision,
					current->mailbox->extent, camera->identity, camera->revision, camera->renderExtent) &&
				current->mailbox->format == format &&
				current->offeredLightRevision == (lighting.inventory ? lighting.inventory->revision : 0) &&
				current->offeredLighting.particles == lighting.particles &&
				current->offeredLighting.amdRayRegeneration == lighting.amdRayRegeneration &&
				current->offeredLighting.transportTuning == lighting.transportTuning &&
				current->offeredLighting.nativeReconstruction == lighting.nativeReconstruction &&
				current->offeredLighting.sampling.Pack() == lighting.sampling.Pack() &&
				current->offeredLighting.sampling.PackLayout() == lighting.sampling.PackLayout() &&
				current->offeredLighting.radianceCache == lighting.radianceCache &&
				current->offeredLighting.rayTuning == lighting.rayTuning &&
				current->offeredLighting.cacheTuning == lighting.cacheTuning &&
				current->offeredLighting.eyeAdaptation == lighting.eyeAdaptation &&
				current->offeredLighting.exposureTuning == lighting.exposureTuning &&
				current->offeredLighting.ambient == lighting.ambient &&
				current->offeredLighting.ambientX == lighting.ambientX &&
				current->offeredLighting.ambientY == lighting.ambientY &&
				current->offeredLighting.ambientZ == lighting.ambientZ &&
				current->offeredLighting.sunDirection == lighting.sunDirection &&
				current->offeredLighting.sunColor == lighting.sunColor &&
				current->offeredLighting.skySunColor == lighting.skySunColor &&
				current->offeredLighting.skyUpper == lighting.skyUpper &&
				current->offeredLighting.skyLower == lighting.skyLower &&
				current->offeredLighting.skyHorizon == lighting.skyHorizon &&
				current->offeredLighting.fogNearColor == lighting.fogNearColor &&
				current->offeredLighting.fogFarColor == lighting.fogFarColor &&
				current->offeredLighting.fogParameters == lighting.fogParameters &&
				(mode == kPrimaryDiagnosticClear ||
					((!scene || (current->offeredScene.lock() == scene && current->offeredSceneValue == scene->producerValue)) &&
						(!characters || (current->offeredCharacters.lock() == characters && current->offeredCharacterValue == characters->readyValue))));
		};
		for (;;) {
			if (required)
				current->busy.wait(true, std::memory_order_acquire);
			if (globals::game::quitGame || GpuDeviceRemoved(backend.d3d12Device.get()) || state.load(std::memory_order_acquire) != current)
				return;
			{
				std::scoped_lock lock(current->mutex);
				if (matches())
					return;
				// A superseded image cannot be consumed and must not occupy an output slot.
				if (required && !current->busy.load(std::memory_order_acquire))
					current->mailbox.reset();
			}
			if (current->busy.exchange(true, std::memory_order_acq_rel)) {
				if (!required)
					return;
				continue;
			}
			const auto scheduler = DX12::GetTaskScheduler();
			auto task = [current, camera, scene, characters, format, mode, diffuse, lighting] {
				current->Run(*camera, scene, characters, format, mode, diffuse, lighting);
			};
			if (!scheduler || !scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, task)) {
				++current->rejected;
				if (required) {
					// No queued task owns this recording. Finish on the render owner rather than dropping the frame.
					task();
				} else {
					current->busy.store(false, std::memory_order_release);
					current->busy.notify_all();
					return;
				}
			}
			if (!required)
				return;
			current->busy.wait(true, std::memory_order_acquire);
			{
				std::scoped_lock lock(current->mutex);
				if (matches())
					return;
			}
			if (!current->retrySlot)
				return; // Terminal recording/allocation failure: NC displays unavailable color.
			// Keep the existing two slots. Let submitted native presentation or compatibility consumption retire before retrying.
			// Never hold the mailbox mutex or a worker slot while waiting for retirement.
			if (backend.d3d11Context)
				backend.d3d11Context->Flush();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}

	std::optional<NativeComposite::Output> PrimaryVisibility::Take(const NativeCameraSnapshot& camera, uint32_t mode)
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current)
			return {};
		std::scoped_lock lock(current->mutex);
		auto result = std::exchange(current->mailbox, std::nullopt);
		if (!result)
			return {};
		if (current->mailboxMode != mode || !NativeComposite::MatchesDiagnostic(result->identity, result->cameraRevision,
			result->extent, camera.identity, camera.revision, camera.renderExtent)) {
			++current->stale;
			return {};
		}
		++current->consumed;
		return result;
	}

	nlohmann::json PrimaryVisibility::GetStatus() const
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current)
			return { { "active", false } };
		return { { "active", true }, { "busy", current->busy.load() }, { "dispatches", current->dispatched.load() },
			{ "clears", current->clears.load() }, { "published", current->published.load() }, { "taken", current->consumed.load() },
			{ "stale", current->stale.load() }, { "busySkipped", current->busySkipped.load() }, { "schedulerRejected", current->rejected.load() },
			{ "unavailableScene", current->unavailable.load() }, { "slotDeferred", current->slotDeferred.load() }, { "failures", current->failures.load() },
			{ "deviceMismatch", current->deviceMismatch.load() }, { "lateDiagnostic", current->lateDiagnostic.load() },
			{ "cameraRevision", current->lastRevision.load() }, { "width", current->lastWidth.load() }, { "height", current->lastHeight.load() },
			{ "domains", current->lastDomains.load() }, { "frameAllocationBytes", current->lastBytes.load() },
			{ "availableBudgetBytes", current->budgetAvailable.load() }, { "samplingLayoutActive", current->activeSamplingLayout.load() }, { "amdRayRegenerationMask", current->amdRayRegenerationMask.load() }, { "amdCacheActive", current->amdCacheActive.load() }, { "amdCacheFrames", current->amdCacheFrames.load() }, { "gpuTimingValid", current->timingValid.load() }, { "gpuMs", current->lastGpuMs.load() } };
	}
}

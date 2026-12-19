#include "NativePrimaryVisibility.h"
#include "NativePipelineStartup.h"
#include "DX12NativeScene.h"
#include "DX12Control.h"
#include "../Upscaling.h"
#include "../ExtendedMaterials.h"
#include "../VanillaFresnel.h"
#include "../FoliageLighting.h"
#include "../SubsurfaceScattering.h"
#include "TruePBR.h"
#include "../Upscaling/DX12SwapChain.h"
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
#include "NativeWeatherField.h"
#include "NativeStats.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"
#include "../NativeComposite/ComputePasses.h"
#include "../NativeComposite/ParticleStrips.h"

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
#include <condition_variable>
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
		struct EnvironmentConstants
		{
			struct Cloud
			{
				std::array<float, 4> color{}, uv{};
				std::array<uint32_t, 4> textures{};
			};
			std::array<Cloud, 32> clouds{};
			std::array<uint32_t, 4> textures{};
			std::array<uint32_t, 4> discModes{};
			std::array<std::array<float, 4>, 3> disc{}, tint{};
			std::array<std::array<float, 4>, 3> starBasis{};
			std::array<float, 4> sunGlare{}, moonGlare{}, skyTuning{};
			std::array<float, 4> sky{}, waterMultiplier{}, submergedColor{}, submergedRange{};
			std::array<uint32_t, 4> waterNormals{};
			std::array<std::array<float, 4>, 3> waterMotion{};
			std::array<float, 4> flowGrid{};
			std::array<std::array<uint32_t, 4>, 7> flowCells{};
		};
		static_assert(sizeof(EnvironmentConstants) == (32 * 3 + 22 + 8) * 16);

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
			EnvironmentConstants environment{};
			std::array<float, 4> fresnelBase{}, fresnelEnvironment{};
			std::array<uint32_t, 4> materialOptions{};
			std::array<float, 4> materialLighting{};
			SubsurfaceScattering::BlurCB diffusion{};
			NativeRays::WeatherInputs weather{};
			WeatherFieldConstants field{};
		};
		static_assert(offsetof(Constants, viewProjection) == 160);
		static_assert(offsetof(Constants, unjitteredViewProjection) == 256);
		static_assert(sizeof(SubsurfaceScattering::BlurCB) == 48 * 16);
		static_assert(sizeof(Constants) == 960 + sizeof(EnvironmentConstants) + sizeof(SubsurfaceScattering::BlurCB) + sizeof(NativeRays::WeatherInputs) + sizeof(WeatherFieldConstants));
		constexpr auto kConstantBytes = (sizeof(Constants) + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1) &
			~size_t(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1);

		enum class PrimaryPass : uint32_t { Visibility = 0, Diagnostic = 3, WeatherDepth = 4 };

		// Per-tile lists have a separate frame-owned upload from the light inventory. Offsets
		// are absolute bytes. A tile retains its nearest layers on overflow.
		bool AppendParticles(std::vector<uint32_t>& words, Constants& c, const NativeRays::ParticleFrame& frame,
			const std::vector<std::array<uint32_t, 2>>& textures, bool distortionReady)
		{
			constexpr uint32_t tileSize = 32, maxLayers = 64;
			struct Sprite {
				float x, y, rx, ry, depth, radius;
				uint32_t texture, blendCode;
				std::array<float, 4> color, uvTransform;
				uint32_t palette, flags;
				float cosine, sine, softDepth;
				uint32_t alphaTest;
				uint32_t stripIndex = UINT32_MAX;  // CPU only
				float HalfWidth() const { return stripIndex != UINT32_MAX ? rx : std::abs(cosine) * rx + std::abs(sine) * ry; }
				float HalfHeight() const { return stripIndex != UINT32_MAX ? ry : std::abs(sine) * rx + std::abs(cosine) * ry; }
			};
			static_assert(offsetof(Sprite, stripIndex) == 88 && sizeof(Sprite) == 92);
			std::vector<NativeComposite::StripQuad> quads;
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
				if (!emitter.textureless && textures[i][0] >= c.diffuseCount) continue;
				const uint32_t flags = (emitter.paletteFlags & 3u) | ((emitter.clampMode & 3u) << 2u) |
					(emitter.textureless ? 16u : 0u) | (emitter.distortion && distortionReady ? 32u : 0u);
				for (const auto& strip : emitter.strips) {
					NativeComposite::ProjectStrip(strip, matrix, { c.positionAdjust.x, c.positionAdjust.y, c.positionAdjust.z },
						float(c.width), float(c.height), sy, [&](const NativeComposite::StripQuad& quad, const auto& tint,
							const auto& uv, const auto& side) {
							const auto& a = quad.start;
							const auto& b = quad.end;
							const float left = std::min({ a[0], a[2], b[0], b[2] }), right = std::max({ a[0], a[2], b[0], b[2] });
							const float top = std::min({ a[1], a[3], b[1], b[3] }), bottom = std::max({ a[1], a[3], b[1], b[3] });
							if (!std::isfinite(left + right + top + bottom) || right < 0.f || bottom < 0.f ||
								left >= c.width || top >= c.height || right <= left || bottom <= top)
								return;
							sprites.push_back({ (left + right) * 0.5f, (top + bottom) * 0.5f,
								(right - left) * 0.5f, (bottom - top) * 0.5f, (quad.depth[0] + quad.depth[1] + quad.depth[2] + quad.depth[3]) * 0.25f,
								0.f, textures[i][0], emitter.blendCode, tint, uv, textures[i][1], flags | 64u,
								side[0], side[1], emitter.softDepth, emitter.alphaTest, uint32_t(quads.size()) });
							quads.push_back(quad);
						});
				}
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
						particle.uvTransform, textures[i][1], flags, std::cos(particle.angle), std::sin(particle.angle),
						emitter.softDepth, emitter.alphaTest };
					const float hx = sprite.HalfWidth(), hy = sprite.HalfHeight();
					if (px + hx >= 0 && px - hx < c.width && py + hy >= 0 && py - hy < c.height)
						sprites.push_back(sprite);
				}
			}
			TracyPlot("NativeComposite.StripSegments", int64_t(quads.size()));
			TracyPlot("NativeComposite.Billboards", int64_t(sprites.size() - quads.size()));
			if (sprites.empty()) return false;
			const bool reverse = (c.guideFlags & 2u) != 0;
			std::stable_sort(sprites.begin(), sprites.end(), [reverse](const Sprite& a, const Sprite& b) {
				return reverse ? a.depth > b.depth : a.depth < b.depth;
			});
			const uint32_t cols = (c.width + tileSize - 1) / tileSize, rows = (c.height + tileSize - 1) / tileSize;
			const size_t tileCount = size_t(cols) * rows;
			// Keep one contiguous scratch list. No allocation or growth per covered tile.
			auto lists = std::make_unique_for_overwrite<uint32_t[]>(tileCount * maxLayers);
			std::vector<uint8_t> counts(tileCount);
			std::vector<uint32_t> fullColumns(rows);
			words.reserve(sprites.size() * (offsetof(Sprite, stripIndex) / 4) +
				quads.size() * (sizeof(NativeComposite::StripQuad) / 4) + tileCount * 2);
			size_t references = 0;
			for (const auto& s : sprites) {
				const float hx = s.HalfWidth(), hy = s.HalfHeight();
				const auto address = uint32_t(words.size() * 4);
				const auto packed = std::bit_cast<std::array<uint32_t, sizeof(Sprite) / 4>>(s);
				words.insert(words.end(), packed.begin(), packed.end() - 1);
				if (s.stripIndex != UINT32_MAX) {
					const auto quad = std::bit_cast<std::array<uint32_t, sizeof(NativeComposite::StripQuad) / 4>>(quads[s.stripIndex]);
					words.insert(words.end(), quad.begin(), quad.end());
				}
				const auto tile = [](float p, uint32_t extent) { return uint32_t(std::clamp(p, 0.f, float(extent - 1))) / tileSize; };
				const auto x0 = tile(s.x - hx, c.width), x1 = tile(s.x + hx, c.width);
				const auto y0 = tile(s.y - hy, c.height), y1 = tile(s.y + hy, c.height);
				for (auto y = y0; y <= y1; ++y) {
					if (fullColumns[y] == cols)
						continue;
					for (auto x = x0; x <= x1; ++x) {
						const size_t index = size_t(y) * cols + x;
						auto& count = counts[index];
						if (count == maxLayers)
							continue;
						lists[index * maxLayers + count++] = address;
						++references;
						if (count == maxLayers)
							++fullColumns[y];
					}
				}
			}
			const size_t table = words.size();
			words.reserve(table + tileCount * 2 + references);
			words.resize(table + tileCount * 2);
			c.padding[0] = uint32_t(table * 4);
			c.padding[1] = cols;
			c.padding[2] = tileSize;
			for (size_t i = 0; i < tileCount; ++i) {
				words[table + i * 2] = uint32_t(words.size() * 4);
				words[table + i * 2 + 1] = counts[i];
				for (size_t j = counts[i]; j; --j)
					words.push_back(lists[i * maxLayers + j - 1]);
			}
			return distortionReady && std::ranges::any_of(sprites, [](const auto& sprite) { return (sprite.flags & 32u) != 0u; });
		}

		struct Pipeline
		{
			winrt::com_ptr<ID3D12RootSignature> root;
			winrt::com_ptr<ID3D12StateObject> state;
			winrt::com_ptr<ID3D12Resource> table, glintNoise;
			mutable std::atomic<bool> glintNoiseReady{ false };
			static constexpr uint32_t kGlintSide = 128;

			std::shared_ptr<Pipeline> amdApply;
			NativeComposite::ComputePasses composite;
			winrt::com_ptr<ID3D12PipelineState> reconstruct, clearCaches, weatherUpdate, packRR;

			static void Compute(ID3D12GraphicsCommandList* commands, ID3D12PipelineState* pass, uint32_t width, uint32_t height)
			{
				commands->SetPipelineState(pass);
				commands->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
			}
			uint64_t rootHash = 0;

			explicit Pipeline(ID3D12Device5* device, bool staticOnly = false)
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
				D3D12_ROOT_PARAMETER params[26]{};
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
				params[24].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
				params[24].Descriptor.ShaderRegister = 36;
				params[25].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
				params[25].Descriptor.ShaderRegister = 37;
				D3D12_STATIC_SAMPLER_DESC sampler{};
				sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
				sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
				sampler.MaxAnisotropy = 1;
				sampler.MaxLOD = D3D12_FLOAT32_MAX;
				sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
				sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
				// The early pass has its own compact root signature. It never references a
				// descriptor heap, animation buffers, history, lights or texture residency.
				const D3D12_ROOT_SIGNATURE_DESC signature{ staticOnly ? 3u : UINT(std::size(params)), params,
					staticOnly ? 0u : 1u, staticOnly ? nullptr : &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE };
				winrt::com_ptr<ID3DBlob> serialized, errors;
				const auto serializedResult = D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put());
				if (FAILED(serializedResult) && errors)
					logger::error("[NativeVisibility] Root signature: {}", std::string_view(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
				DX::ThrowIfFailed(serializedResult);
				rootHash = PipelineFingerprint(serialized->GetBufferPointer(), serialized->GetBufferSize());
				DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(root.put())));

				if (!staticOnly)
					glintNoise = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
						CD3DX12_RESOURCE_DESC::Buffer(kGlintSide * kGlintSide * 16u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeMaterials::GlintNoise");
				CreateRayProgram(device, staticOnly, false);
			}

			Pipeline(ID3D12Device5* device, const Pipeline& primary) :
				root(primary.root), rootHash(primary.rootHash)
			{
				CreateRayProgram(device, false, true);
			}

			void CreateRayProgram(ID3D12Device5* device, bool staticOnly, bool amdOnly)
			{
				const auto* file = staticOnly ? "NativeStaticVisibility.dxil" :
					amdOnly ? "NativeAmdCacheApply.dxil" : "NativePrimaryVisibility.dxil";
				const auto bytes = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / file, kMaxBytecodeBytes);
				const D3D12_EXPORT_DESC exports[]{
					{ staticOnly ? L"StaticPrimaryRayGen" : amdOnly ? L"ApplyAmdCacheRayGen" : L"PrimaryRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"PrimaryMiss", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"PrimaryClosestHit", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"PrimaryAnyHit", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"DiagnosticRayGen", nullptr, D3D12_EXPORT_FLAG_NONE },
					{ L"WeatherDepthRayGen", nullptr, D3D12_EXPORT_FLAG_NONE }
				};
				const D3D12_DXIL_LIBRARY_DESC library{ { bytes.data(), bytes.size() }, staticOnly ? 3u : amdOnly ? 4u : UINT(std::size(exports)), exports };
				D3D12_HIT_GROUP_DESC hit{};
				hit.HitGroupExport = L"PrimaryHitGroup";
				hit.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
				hit.ClosestHitShaderImport = L"PrimaryClosestHit";
				hit.AnyHitShaderImport = staticOnly ? nullptr : L"PrimaryAnyHit";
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
				{
					ZoneScopedN("FullNative::CreateDXRStateObject");
					DX::ThrowIfFailed(device->CreateStateObject(&description, IID_PPV_ARGS(state.put())));
				}
				winrt::com_ptr<ID3D12StateObjectProperties> properties;
				DX::ThrowIfFailed(state->QueryInterface(IID_PPV_ARGS(properties.put())));
				const wchar_t* names[]{ exports[0].Name, L"PrimaryMiss", L"PrimaryHitGroup", L"DiagnosticRayGen", L"WeatherDepthRayGen" };
				std::array<std::byte, std::size(names) * kTableAlignment> records{};
				for (size_t i = 0; i < (staticOnly || amdOnly ? 3u : std::size(names)); ++i) {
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

		constexpr uint32_t kRequiredPassCount = 5 + NativeComposite::ComputePasses::Count;
		// Optional members are written once and read only after acquiring their ready bit.
		// The frame holds the primary program and its extensions through GPU retirement.
		struct Programs
		{
			winrt::com_ptr<ID3D12Device> device;
			std::shared_ptr<Pipeline> visibility, early;
			SkinningPipeline skinning;
			uint32_t startupOptions = 0;
			std::atomic<uint32_t> attempted{}, prepared{};
			std::atomic<bool> extending{};

			uint32_t TaskCount() const { return kRequiredPassCount + std::popcount(startupOptions); }

			void BuildOption(uint32_t bit)
			{
				ZoneScopedN("FullNative::OptionalPipeline");
				attempted.fetch_or(bit, std::memory_order_relaxed);
				try {
					auto dxr = device.as<ID3D12Device5>();
					if (bit == StaticOverlap)
						early = std::make_shared<Pipeline>(dxr.get(), true);
					else if (bit == RegenerationPack)
						visibility->packRR = LoadNativeCompute(dxr.get(), visibility->root.get(), visibility->rootHash,
							"PackNativeRayRegeneration.dxil", kMaxBytecodeBytes);
					else if (bit == AmdCacheApply)
						visibility->amdApply = std::make_shared<Pipeline>(dxr.get(), *visibility);
					else
						return;
					prepared.fetch_or(bit, std::memory_order_release);
				} catch (const std::exception& e) {
					logger::warn("[Full Native] Optional pipeline {} unavailable for this revision: {}", bit, e.what());
				}
			}
		};

		struct ProgramStore
		{
			std::mutex mutex;
			uint64_t generation = 1;
			std::shared_ptr<Programs> staging;
			std::atomic<std::shared_ptr<Programs>> ready;
		};

		// The shader cache is shut down explicitly by the plugin. Keep the
		// synchronization object alive through late singleton destructors.
		ProgramStore& ProgramCache()
		{
			static auto* const store = new ProgramStore;
			return *store;
		}
	}

	std::function<void()> TakeOptionalPipelineTask()
	{
		auto programs = ProgramCache().ready.load(std::memory_order_acquire);
		if (!programs)
			return {};
		const uint32_t missing = globals::features::dx12Control.Scene().RequestedPipelineOptions() &
			~programs->attempted.load(std::memory_order_acquire);
		if (!missing || programs->extending.exchange(true, std::memory_order_acq_rel))
			return {};
		// A cancelled queue entry must release admission even when never executed.
		struct Ticket {
			std::weak_ptr<Programs> weak;
			~Ticket()
			{
				if (auto current = weak.lock())
					current->extending.store(false, std::memory_order_release);
			}
		};
		try {
			auto ticket = std::make_shared<Ticket>();
			ticket->weak = programs;
			return [ticket, bit = missing & (0u - missing)] {
				const auto active = ticket->weak.lock();
				if (active && active == ProgramCache().ready.load(std::memory_order_acquire) &&
					!globals::game::quitGame && !GpuDeviceRemoved(active->device.get())) {
					active->BuildOption(bit);
					Stats::SampleMemory(active->device.get());
				}
			};
		} catch (...) {
			programs->extending.store(false, std::memory_order_release);
			throw;
		}
	}

	uint32_t StartupPipelineTaskCount()
	{
		auto device = globals::features::upscaling.dx12SwapChain.d3d12Device;
		if (!device || GpuDeviceRemoved(device.get()))
			return 0;
		auto& cache = ProgramCache();
		std::scoped_lock lock(cache.mutex);
		if (!cache.staging || cache.staging->device.get() != device.get()) {
			cache.staging = std::make_shared<Programs>();
			cache.staging->device = std::move(device);
			cache.staging->startupOptions = globals::features::dx12Control.Scene().RequestedPipelineOptions();
		}
		return cache.staging->TaskCount();
	}

	void InvalidateStartupPipelines(uint64_t generation)
	{
		auto& cache = ProgramCache();
		std::shared_ptr<Programs> pending;
		std::shared_ptr<const Programs> active;
		{
			std::scoped_lock lock(cache.mutex);
			if (generation <= cache.generation)
				return;
			cache.generation = generation;
			pending = std::move(cache.staging);
			active = cache.ready.exchange({}, std::memory_order_acq_rel);
		}
		// Never take the driver-creation path under a lifecycle lock. Frame,
		// pose and early traversal leases keep referenced programs fence-safe.
	}

	SkinningPipeline AcquireNativeSkinning(ID3D12Device* device)
	{
		const auto active = ProgramCache().ready.load(std::memory_order_acquire);
		return active && active->device.get() == device ? active->skinning : SkinningPipeline{};
	}

	bool PrepareStartupPipeline(uint32_t index, uint64_t generation)
	{
		ZoneScopedN("FullNative::PrepareStartupPipeline");
		auto& cache = ProgramCache();
		std::shared_ptr<Programs> programs;
		{
			std::scoped_lock lock(cache.mutex);
			if (generation != cache.generation || !cache.staging || index >= cache.staging->TaskCount())
				return false;
			programs = cache.staging;
		}
		try {
			auto device = programs->device.as<ID3D12Device5>();
			if (GpuDeviceRemoved(device.get()))
				throw std::runtime_error("Native pipeline device removed");
			Stats::SampleMemory(device.get());
			if (index == 0) {
				programs->visibility = std::make_shared<Pipeline>(device.get());
			} else if (index == 1) {
				programs->skinning = NativeCharacterCasters::CreateSkinning(device.get(), true);
			} else if (index < kRequiredPassCount) {
				auto& main = *programs->visibility;
				if (index < 4) {
					auto& target = index == 2 ? main.reconstruct : main.clearCaches;
					target = LoadNativeCompute(device.get(), main.root.get(), main.rootHash,
						index == 2 ? "ReconstructNativeLighting.dxil" : "ClearNativeCaches.dxil", kMaxBytecodeBytes);
				} else if (index == 4) {
					main.weatherUpdate = LoadNativeCompute(device.get(), main.root.get(), main.rootHash,
						"UpdateNativeWeather.dxil", kMaxBytecodeBytes);
				} else {
					main.composite.InitializePass(device.get(), main.root.get(), main.rootHash, kMaxBytecodeBytes, index - 5);
				}
			} else {
				const auto left = programs->startupOptions & ~programs->attempted.load(std::memory_order_relaxed);
				programs->BuildOption(left & (0u - left));
			}
			Stats::SampleMemory(device.get());
			std::scoped_lock lock(cache.mutex);
			if (generation != cache.generation || programs != cache.staging)
				return false;
			if (index + 1 == programs->TaskCount()) {
				cache.ready.store(programs, std::memory_order_release);
				cache.staging.reset();
			}
			return true;
		} catch (const std::exception& error) {
			logger::error("[Full Native] Pipeline task {} failed: {}", index + 1, error.what());
			std::scoped_lock lock(cache.mutex);
			if (programs == cache.staging)
				cache.staging.reset();
			return false;
		}
	}

	namespace
	{
		// Independent recording ownership lets the final command list use the
		// same visibility allocation immediately, without resetting a live allocator.
		struct StaticTraversal
		{
			std::shared_ptr<const Pipeline> rays;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
			winrt::com_ptr<ID3D12Resource> constants, target;
			winrt::com_ptr<ID3D12Fence> fence;
			std::shared_ptr<const TopLevel> scene;
			NativeComposite::FrameIdentity identity{};
			uint64_t cameraRevision = 0, geometryRevision = 0, producerValue = 0, readyValue = 0;
			NativeComposite::Extent extent{};
			bool failed = false;

			StaticTraversal(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type, std::shared_ptr<const Pipeline> program) : rays(std::move(program))
			{
				DX::ThrowIfFailed(device->CreateCommandAllocator(type, IID_PPV_ARGS(allocator.put())));
				DX::ThrowIfFailed(device->CreateCommandList(0, type, allocator.get(), nullptr, IID_PPV_ARGS(commands.put())));
				DX::ThrowIfFailed(commands->Close());
				DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));
				constants = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD,
					CD3DX12_RESOURCE_DESC::Buffer(kConstantBytes), D3D12_RESOURCE_STATE_GENERIC_READ);
			}

			bool Matches(const NativeCameraSnapshot& camera, const std::shared_ptr<const TopLevel>& publication,
				ID3D12Resource* buffer) const
			{
				return !failed && readyValue && target.get() == buffer && scene && scene == publication &&
					producerValue == scene->producerValue && geometryRevision == scene->geometryRevision &&
					NativeComposite::MatchesDiagnostic(identity, cameraRevision, extent, camera.identity, camera.revision, camera.renderExtent);
			}

			void Submit(ID3D12CommandQueue* queue, const NativeCameraSnapshot& camera,
				std::shared_ptr<const TopLevel> publication, const winrt::com_ptr<ID3D12Resource>& buffer)
			{
				identity = camera.identity;
				cameraRevision = camera.revision;
				extent = camera.renderExtent;
				target = buffer;
				scene = std::move(publication);
				producerValue = scene->producerValue;
				geometryRevision = scene->geometryRevision;
				Constants data{};
				data.inverseProjection = camera.inverseProjection.Transpose();
				data.inverseView = camera.inverseView.Transpose();
				data.positionAdjust = float4(camera.entry.posAdjust.x, camera.entry.posAdjust.y, camera.entry.posAdjust.z, 0);
				data.width = extent.width;
				data.height = extent.height;
				data.projectionMode = ProjectionMode(data.inverseProjection);
				Util::WriteNativeUpload(constants.get(), &data, sizeof(data));
				DX::ThrowIfFailed(allocator->Reset());
				DX::ThrowIfFailed(commands->Reset(allocator.get(), nullptr));
				commands->SetComputeRootSignature(rays->root.get());
				commands->SetComputeRootConstantBufferView(0, constants->GetGPUVirtualAddress());
				commands->SetComputeRootShaderResourceView(1, scene->acceleration->GetGPUVirtualAddress());
				commands->SetComputeRootUnorderedAccessView(2, target->GetGPUVirtualAddress());
				rays->Dispatch(commands.get(), extent.width, extent.height);
				const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(target.get());
				commands->ResourceBarrier(1, &ordered);
				DX::ThrowIfFailed(commands->Close());
				ID3D12CommandList* lists[]{ commands.get() };
				const auto next = readyValue + 1;
				readyValue = UINT64_MAX;
				queue->ExecuteCommandLists(1, lists);
				DX::ThrowIfFailed(queue->Signal(fence.get(), next));
				readyValue = next;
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
			uint32_t logCapacity = 16, requestedLogCapacity = 16, resetSerial = 0;
			std::array<float, 4> lastSun{}, lastAmbient{};
			bool cachePreviousValid = false, cacheInitialized = false;
			NativeRays::RadianceCacheMode cacheRequested = NativeRays::RadianceCacheMode::Off;
			std::unique_ptr<NativeRays::AmdRadianceCache> amdCache;
			std::unique_ptr<RayRegeneration> regeneration;
			bool regenerationRequested = false, filterEnabled = true;
			std::array<float, 4> rayTuning{};
			std::array<float, 6> cacheTuning{};
			std::array<float, 12> transportTuning{};
			bool valid = false, previousValid = false;
			uint64_t bytes = 0, cacheBytes = 0, requestedHistoryBytes = 0;
			int64_t retryAfter = 0;
		};

		std::shared_ptr<RadianceHistory> CreateRadianceHistory(ID3D12Device* device, NativeComposite::Extent extent, uint64_t tracked, NativeRays::RadianceCacheMode cacheRequested, const NativeRays::SamplingPolicy& sampling, bool regenerationRequested, bool filterEnabled,
			const std::array<float, 4>& rayTuning, const std::array<float, 6>& cacheTuning, uint32_t logCapacity)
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
			if (filterEnabled && historyBytes <= (UINT64_MAX - rawBytes) / 2)
				result->requestedHistoryBytes = rawBytes + historyBytes * 2;
			result->cacheRequested = cacheRequested;
			result->layoutKey = sampling.PackLayout();
			result->regenerationRequested = regenerationRequested;
			result->filterEnabled = filterEnabled;
			result->rayTuning = rayTuning;
			result->cacheTuning = cacheTuning;
			// Native filtering owns a complete raw + dual-history set. If admission
			// fails, keep full-density unfiltered lighting instead of filtering spatially.
			// Skin diffusion alone reuses the primary visibility record.
			const bool useRaw = filterEnabled || regenerationRequested || cacheRequested == NativeRays::RadianceCacheMode::AmdFsr;
			const bool admitted = filterEnabled ?
				NativeRays::AdmitRadianceHistory(rawBytes, historyBytes, tracked, allowance) :
				(rawBytes && rawBytes <= NativeRays::kMaxRadianceHistoryBytes && tracked <= allowance && rawBytes <= allowance - tracked);
			if (useRaw && admitted) {
				try {
					result->scratch = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, rawDesc,
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeRays::RawRadiance");
					if (filterEnabled)
						for (auto& buffer : result->history)
							buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, historyDesc,
								D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeRays::RadianceHistory");
					result->bytes = rawBytes + (filterEnabled ? historyBytes * 2 : 0);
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
			result->requestedLogCapacity = logCapacity;
			if (cacheRequested == NativeRays::RadianceCacheMode::NativeSpatial) {
				// Downsize on budget pressure. The final uint4 holds opt-in GPU counters.
				for (uint32_t power = std::clamp(logCapacity, 14u, 20u); power >= 14u; --power) {
					const auto desc = CD3DX12_RESOURCE_DESC::Buffer((1ull << power) * kNativeCacheRecordBytes + 16,
						D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!NativeRays::AdmitRadianceCache(allocation, tracked + result->bytes, allowance))
						continue;
					try {
						for (auto& buffer : result->cache)
							buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc,
								D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeRays::SpatialRadianceCache");
						result->logCapacity = power;
						result->cacheBytes = allocation * 2;
						result->bytes += result->cacheBytes;
						break;
					} catch (const std::exception&) {
						result->cache = {};
					}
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
			// Remember empty and over-cap configurations. Repeating device queries
			// every frame cannot change the fixed history limit. Temporary pressure
			// gets a throttled retry once the sampled budget has recovered.
			if (useRaw && !result->scratch &&
				(filterEnabled ? NativeRays::AdmitRadianceHistory(rawBytes, historyBytes, 0, UINT64_MAX) :
					rawBytes && rawBytes <= NativeRays::kMaxRadianceHistoryBytes))
				result->retryAfter = Util::QpcDeadlineAfterMs(Util::GetQpcTicks(), Util::GetQpcFrequency(), 2000);
			return result;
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
			winrt::com_ptr<ID3D12Resource> visibility, constants, diffuseReady, lightingGrid, effectTiles, exposure, weatherField, distortionSource;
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
			uint64_t lightGridSerial = 0, gridAllocation = 0, effectAllocation = 0;
			std::array<float, 3> shadowPolicy{};
			uint32_t skyMeshStart = 0;
			std::array<NativeRays::SkyDome::Mesh, 33> skyMeshes{};
			winrt::com_ptr<ID3D12Resource> cacheReadback;
			uint32_t pendingCacheMode = 0;
			Stats::GpuTimeline<8> gpu;
			bool timingPending = false;
			uint32_t timingFrame = 0;
		};

		// Header word 15 holds the star projector address. A zero address selects
		// the analytic fallback. The grid retains its entire 16-word header even
		// with no local lights, so sky evaluation never depends on LLF activity.
		void UploadLightGrid(Frame& frame, ID3D12Device* device, uint64_t tracked,
			const NativeRays::LightGrid& grid, uint64_t serial, const std::array<float, 3>& policy, const NativeRays::EnvironmentInputs& source,
			EnvironmentConstants& environment)
		{
			struct Projector
			{
				std::array<std::array<float, 3>, 3> axes;
				uint32_t mesh;
				float scale;
				bool operator==(const Projector&) const = default;
			};
			static_assert(sizeof(Projector) == 44);
			constexpr uint32_t tailLimit = 512u * 1024u;
			const auto gridBytes = uint32_t(grid.words.size() * sizeof(uint32_t));
			std::array<Projector, 33> projectors{};
			std::array<uint32_t, 33> offsets{};
			decltype(frame.skyMeshes) meshes{};
			uint32_t meshCount = 0, projectorCount = 0;
			const uint32_t meshStart = gridBytes + uint32_t(sizeof(projectors));
			uint32_t end = meshStart;
			const auto append = [&](const NativeRays::SkyDome& dome) -> uint32_t {
				if (!dome.mesh || dome.mesh->empty()) return 0;
				uint32_t m = 0;
				while (m < meshCount && meshes[m] != dome.mesh) ++m;
				if (m == meshCount) {
					const auto bytes = dome.mesh->size() * sizeof(uint32_t);
					if (bytes > tailLimit - (end - gridBytes)) return 0;
					meshes[m] = dome.mesh;
					offsets[m] = end;
					end += uint32_t(bytes);
					++meshCount;
				}
				const Projector data{ dome.axes, offsets[m], dome.scale };
				uint32_t p = 0;
				while (p < projectorCount && projectors[p] != data) ++p;
				if (p == projectorCount) projectors[projectorCount++] = data;
				return gridBytes + p * uint32_t(sizeof(Projector));
			};
			uint32_t stars = environment.textures[3] == UINT32_MAX ? 0u : append(source.stars);
			const size_t clouds = std::min(source.clouds.size(), environment.clouds.size());
			if (environment.sky[3] > 0.f)
				for (size_t i = 0; i < clouds; ++i)
					environment.clouds[i].textures[3] = append(source.clouds[i].projection);

			const auto capacity = frame.lightingGrid ? frame.lightingGrid->GetDesc().Width : 0;
			const auto allocate = [&](uint32_t bytes) {
				const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
				const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (bytes > gridBytes) {
					const auto limit = VideoMemoryBudget{}.Query(device, tracked).effectiveBytes;
					if (!allocation || tracked >= limit || allocation > limit - tracked) return false;
				}
				auto buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, desc,
					D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeRays::LightGrid");
				if (!buffer) return false;
				frame.lightingGrid = std::move(buffer);
				frame.allocationBytes = frame.allocationBytes - frame.gridAllocation + allocation;
				frame.gridAllocation = allocation;
				frame.lightGridSerial = 0;
				frame.skyMeshStart = 0;
				return true;
			};
			if (meshCount && end > capacity) {
				bool expanded = false;
				try {
					expanded = allocate(end);
				} catch (const std::exception&) {
					// Keep the ordinary lighting path on devices under pressure.
				}
				if (!expanded) {
					meshes = {};
					meshCount = projectorCount = stars = 0;
					for (auto& cloud : environment.clouds) cloud.textures[3] = 0;
				}
			}
			if (!meshCount && gridBytes > capacity && !allocate(gridBytes))
				throw std::runtime_error("Native light grid allocation failed");

			const bool newGrid = !serial || frame.lightGridSerial != serial;
			const bool newMeshes = meshCount && (meshStart != frame.skyMeshStart || frame.skyMeshes != meshes);
			const bool newPolicy = newGrid || frame.shadowPolicy != policy;
			if (!newPolicy && !meshCount && !frame.skyMeshStart) return;
			Util::NativeUploadMapping mapping(frame.lightingGrid.get());
			if (newGrid) {
				mapping.Write(0, grid.words.data(), gridBytes);
				TracyPlot("NativeRays.ClusteredLights", int64_t(grid.lights));
				TracyPlot("NativeRays.ClusterOverflow", int64_t(grid.overflow));
			}
			if (newPolicy) {
				mapping.Write(12 * sizeof(uint32_t), policy.data(), 3 * sizeof(float));
				frame.shadowPolicy = policy;
			}
			mapping.Write(60, &stars, sizeof(stars));
			if (projectorCount)
				mapping.Write(gridBytes, projectors.data(), projectorCount * sizeof(Projector));
			if (newMeshes)
				for (uint32_t i = 0; i < meshCount; ++i)
					mapping.Write(offsets[i], meshes[i]->data(), meshes[i]->size() * sizeof(uint32_t));
			frame.skyMeshes = std::move(meshes);
			frame.skyMeshStart = meshCount ? meshStart : 0;
			frame.lightGridSerial = serial;
			TracyPlot("NativeRays.SkyProjectionBytes", meshCount ? int64_t(end - gridBytes) : int64_t(0));
		}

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

		// A shared actor object may be present in several disjoint ray domains.
		// Shell layers share the same source object but have distinct motion.
		struct ActorHistoryKey
		{
			uintptr_t object;
			uint32_t actor, slot, shell;
			CharacterSurface::Kind domain;

			bool operator==(const ActorHistoryKey&) const = default;
			uint64_t Hash() const
			{
				uint64_t key = (uint64_t(object) ^ (uint64_t(actor) << 32)) * 0x9e3779b97f4a7c15ull;
				key = (key ^ slot) * 0xd6e8feb86659fd93ull;
				return (key ^ (uint64_t(shell) << 8u) ^ uint64_t(domain)) * 0x9e3779b97f4a7c15ull;
			}
			static ActorHistoryKey From(const CharacterSurface& surface, const CharacterPart& mesh)
			{
				return { mesh.objectIdentity, mesh.actorIdentity, mesh.equipmentSlot, mesh.shellIndex, surface.kind };
			}
		};

		struct ActorHistoryHash
		{
			size_t operator()(const ActorHistoryKey& key) const noexcept { return size_t(key.Hash()); }
		};

		struct RenderedActorPart
		{
			const CharacterSurface* surface = nullptr;
			const CharacterPart* part = nullptr;

			bool Matches(const CharacterSurface& current, const CharacterPart& mesh) const
			{
				return surface && part && surface->kind == current.kind &&
					mesh.localTopology && mesh.localTopology == part->localTopology &&
					mesh.actorIdentity && mesh.actorIdentity == part->actorIdentity &&
					mesh.equipmentSlot == part->equipmentSlot && mesh.nameIdentity == part->nameIdentity &&
					mesh.HistorySource() == part->HistorySource() && mesh.bindPose == part->bindPose &&
					mesh.primitiveCount == part->primitiveCount && mesh.vertexCount == part->vertexCount &&
					NativeGeometry::ValidDynamicRange(part->firstVertex, part->vertexCount, surface->vertexCount);
			}
		};

		DynamicBindings CollectDynamicBindings(const NativeGeometry::Publication* geometry, const CharacterCasterFrame* characters,
			const CharacterCasterFrame* previous)
		{
			using namespace NativeGeometry;
			DynamicBindings result;
			if (geometry) {
				result.textures.paths = geometry->diffusePaths;
				result.textures.linear = geometry->linearTextures;
				result.textures.usesWaterFlow = geometry->usesWaterFlow;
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
			std::unordered_map<ActorHistoryKey, RenderedActorPart, ActorHistoryHash> previousParts;
			if (previous && previous->scope == characters->scope) {
				for (const auto& candidate : previous->surfaces) {
					if (candidate.kind == CharacterSurface::Kind::RigidMover) {
						if (candidate.objectIdentity)
							previousMovers.emplace(candidate.objectIdentity, &candidate);
						continue;
					}
					if (!candidate.partRecords || !candidate.renderPositions ||
						uint64_t(candidate.vertexCount) * 12u > candidate.renderPositions->GetDesc().Width)
						continue;
					for (const auto& part : *candidate.partRecords) {
						if (!part.objectIdentity || !part.localTopology)
							continue;
						const auto [found, unique] = previousParts.try_emplace(ActorHistoryKey::From(candidate, part), RenderedActorPart{ &candidate, &part });
						if (!unique)
							found->second = {}; // Ambiguous ownership cannot supply motion.
					}
				}
			}
			uint32_t matchedActorParts = 0, rejectedActorParts = 0;
			for (uint32_t instance = 0; instance < characters->surfaces.size(); ++instance) {
				const auto& source = characters->surfaces[instance];
				if (!source.partRecords || !source.renderPositions || !source.renderIndices ||
					uint64_t(source.vertexCount) * 12u > source.renderPositions->GetDesc().Width ||
					uint64_t(source.triangleCount) * 12u > source.renderIndices->GetDesc().Width)
					continue;
				const auto positionBuffer = bufferIndex(source.renderPositions.get());
				const auto bindBuffer = source.bindVertices &&
					uint64_t(source.vertexCount) * kCharacterBindStride <= source.bindVertices->GetDesc().Width ?
					bufferIndex(source.bindVertices.get()) : UINT32_MAX;
				const auto indexBuffer = bufferIndex(source.renderIndices.get());
				const CharacterSurface* previousSurface = nullptr;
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
					const auto historyKey = ActorHistoryKey::From(source, part);
					if (source.kind != CharacterSurface::Kind::RigidMover) {
						const auto candidate = previousParts.find(historyKey);
						if (candidate != previousParts.end() && candidate->second.Matches(source, part)) {
							record.previousPositionBuffer = bufferIndex(candidate->second.surface->renderPositions.get());
							record.previousFirstVertex = candidate->second.part->firstVertex;
							record.flags |= kGeometryHasPreviousPositions;
							++matchedActorParts;
						} else {
							++rejectedActorParts;
						}
					} else if (previousBuffer != UINT32_MAX) {
						record.previousPositionBuffer = previousBuffer;
						record.flags |= kGeometryHasPreviousPositions;
					}
					// A recycled geometry address must not inherit history from a different mesh.
					const auto identity = historyKey.Hash() ^ (uint64_t(part.HistorySource()) * 0x9e3779b97f4a7c15ull) ^
						(uint64_t(part.vertexCount) << 32) ^ uint64_t(part.primitiveCount) ^
						(part.localTopology * 0xd6e8feb86659fd93ull) ^ source.deformationTopology;
					record.stableIdentityLow = uint32_t(identity);
					record.stableIdentityHigh = uint32_t(identity >> 32);
					record.transform = source.transform;
					if (previousMover) {
						record.previousTransform = previousMover->transform;
						record.flags |= kGeometryHasPreviousTransform;
					}
					if (source.kind == CharacterSurface::Kind::RigidMover)
						record.flags |= kGeometryRigidMover;
					if (part.shellIndex)
						record.flags |= kGeometryFurShell;
					else if (part.shellCount)
						record.flags |= kGeometryFurRoot;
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
							if (part.rainSurface && (!part.shellIndex || part.shellIndex == part.shellCount) && bindBuffer != UINT32_MAX) {
								record.flags |= kGeometryCharacterRain;
								if (part.heldWeapon)
									record.flags |= kGeometryHeldWeapon;
								entry.bindBuffer = bindBuffer;
							}
							if (part.material.kind == NativeMaterials::Kind::Eye && (record.flags & kGeometryHasEye))
								record.flags |= kGeometryHasNormal;
							else if (part.bindPose && (part.material.features & NativeMaterials::kModelSpaceNormal) &&
								part.material.kind != NativeMaterials::Kind::Effect) {
								record.flags |= kGeometryModelPalette;
								record.flags &= ~(kGeometryHasNormal | kGeometryHasTangent | kGeometryHasHandedness);
							}
							record.flags &= ~kGeometryHasLandWeights;
						} else if (!part.attributes->landWeights.empty()) {
							record.landWeightOffset = record.attributeOffset + uint32_t(part.attributes->VertexBytes());
						}
						result.textures.Bind(record, part.material);
						if (part.shellIndex && part.shellCount && part.furMotion && record.landDiffuse[4] != UINT32_MAX) {
							// Physical shells share path/shape with the root. Their distance
							// fade is camera-relative even when intersected by shadow rays.
							const auto unorm = [](float x) { return uint32_t(std::clamp(x, 0.f, 1.f) * 255.f + 0.5f); };
							const float h = NativeGeometry::FurMotion::ShellHeight(part.shellIndex);
							const float weight = std::clamp(part.furMotion->Layers() - float(part.shellIndex - 1u), 0.f, 1.f);
							record.landWeightOffset = unorm(h) | (unorm(weight * part.furMotion->Density()) << 8u) |
								(unorm(part.furMotion->Wetness()) << 16u);
							result.alphaPaths.push_back(record.landDiffuse[4]);
						}
						if (record.materialIndex != UINT32_MAX && part.alphaTest && (record.flags & kGeometryHasUV)) {
							entry.alphaTest = 1u | (part.alphaComparison << 1u);
							entry.vertexAlpha = part.vertexAlpha ? 1u : 0u;
							entry.alphaThreshold = part.alphaThreshold;
							entry.materialAlpha = part.materialAlpha;
							if (part.material.kind == NativeMaterials::Kind::Effect && record.pbrScales[2] > 0.f) {
								// Soft coverage is resolved after tracing the destination.
								// Effect records use only the low two bytes for alpha and blend.
								const uint32_t threshold = uint32_t(std::clamp(part.alphaThreshold, 0.f, 1.f) * 255.f + 0.5f);
								record.translucencyAlpha = (record.translucencyAlpha & 0xffffu) |
									((threshold | ((part.alphaComparison & 7u) << 8u)) << 16u);
							}
							result.alphaPaths.push_back(record.materialIndex);
						}
					}
				}
			}
			TracyPlot("NativeGeometry.MatchedActorParts", int64_t(matchedActorParts));
			TracyPlot("NativeGeometry.RejectedActorParts", int64_t(rejectedActorParts));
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
			if (geometryCount + diffuseCount + kImageUavCount + 1 > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)
				throw std::runtime_error("NativeGeometry descriptor heap capacity exceeded");
			D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
				frame.traversal ? uint32_t(kImageUavCount + geometryCount + diffuseCount + 1) : 1u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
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
				const bool sameTransfer = frame.linearTextures == dynamic.textures.linear;
				if (!sameTextureSlots || !frame.diffuseReady || frame.diffuseTextures != diffuse || !sameTransfer) {
					// Bit zero means resident. BC5 normals have neither a Z nor an alpha channel.
					const auto readiness = [](const auto& texture) {
						if (!texture) return 0u;
						return texture->format == DXGI_FORMAT_BC5_UNORM || texture->format == DXGI_FORMAT_BC5_TYPELESS ? 3u : 1u;
					};
					std::vector<uint32_t> ready(diffuseCount, 0u);
					for (size_t i = 0; i < diffuseCount; ++i) {
						handle.ptr += step;
						auto texture = i < diffuse.size() ? diffuse[i] : nullptr;
						const auto previous = i < frame.diffuseTextures.size() ? frame.diffuseTextures[i] : nullptr;
						if (sameTextureSlots && texture == previous && sameTransfer &&
							i < std::max<size_t>(1, frame.diffuseTextures.size())) {
							ready[i] = readiness(texture);
							continue;
						}
						if (texture && !SameDevice(texture->resource.get(), device)) {
							diffuse[i].reset();
							texture.reset();
						}
						ready[i] = readiness(texture);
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
			if (traversal)
				frame->gpu.Initialize(device, backend.commandQueue.get());
			DX::ThrowIfFailed(device->CreateCommandAllocator(queueType, IID_PPV_ARGS(frame->allocator.put())));
			DX::ThrowIfFailed(device->CreateCommandList(0, queueType, frame->allocator.get(), nullptr, IID_PPV_ARGS(frame->commands.put())));
			DX::ThrowIfFailed(frame->commands->Close());
			return frame;
		}
	}

	struct PrimaryVisibility::State
	{
		GraphicsBackend backend;
		std::shared_ptr<const Programs> programs;
		std::shared_ptr<const Pipeline> pipeline;
		std::shared_ptr<StaticTraversal> early;
		std::atomic<uint64_t> staticOffers{ 0 }, staticReuses{ 0 }, staticSkips{ 0 };
		std::shared_ptr<RadianceHistory> radiance;
		winrt::com_ptr<ID3D12Resource> exposure;
		std::optional<NativeComposite::FrameIdentity> exposureIdentity;
		uint32_t exposureScope = 0;
		NativeWeatherField weatherField;
		// Two normal slots plus one budget-admitted spill slot when presentation
		// or FG still owns both. Prefer a retired matching allocation every time.
		static constexpr size_t kSlotCount = 3;
		std::array<std::shared_ptr<Frame>, kSlotCount> slots;
		std::mutex mutex;
		std::optional<NativeComposite::Output> mailbox;
		uint32_t mailboxMode = 0;
		std::optional<NativeComposite::FrameIdentity> submittedIdentity;
		std::atomic<uint64_t> duplicateOffers{ 0 };
		std::shared_ptr<const CharacterCasterFrame> temporalCurrent;
		std::optional<NativeComposite::FrameIdentity> temporalIdentity;
		std::shared_ptr<const NativeRays::LightGrid> lightGrid;
		uint64_t lightGridSerial = 0;
		std::atomic<uint32_t> clusteredLights{ 0 }, clusterOverflow{ 0 }, overfullCells{ 0 };
		bool previousCacheOverlay = false;
		std::atomic<bool> busy{ false }, retired{ false }, prefetchQueued{ false };
		std::condition_variable completion;
		std::optional<NativeComposite::FrameIdentity> offered;
		uint64_t offeredRevision = 0;
		std::atomic<uint64_t> timeouts{ 0 };
		bool warned = false, earlyUnavailable = false;

		void Complete()
		{
			{
				std::scoped_lock lock(mutex);
				busy.store(false, std::memory_order_release);
			}
			completion.notify_all();
		}
		std::atomic<uint64_t> dispatched{ 0 }, clears{ 0 }, published{ 0 }, consumed{ 0 }, stale{ 0 }, busySkipped{ 0 }, rejected{ 0 }, unavailable{ 0 }, slotDeferred{ 0 }, failures{ 0 }, deviceMismatch{ 0 }, lateDiagnostic{ 0 };
		std::atomic<uint64_t> lastRevision{ 0 }, lastBytes{ 0 }, budgetAvailable{ 0 };
		std::atomic<uint32_t> lastWidth{ 0 }, lastHeight{ 0 }, lastDomains{ 0 };
		std::atomic<double> lastGpuMs{}, listMs{}, rayMs{}, reconstructionMs{}, compositeMs{}, cacheMs{};
		std::atomic<uint32_t> timedFrame{}, submittedFrame{}, submittedScope{}, staticInstances{}, staticBlas{}, dynamicInstances{}, rigidInstances{};
		std::atomic<uint64_t> staticBytes{}, topBytes{}, staticTriangles{}, actorTriangles{}, prepared{}, observed{}, duplicates{};
		std::atomic<bool> filterActive{ false }, filterRequested{ false };
		std::atomic<uint64_t> historyRequired{ 0 };
		std::atomic<double> publicationWaitMs{ 0 };
		std::atomic<uint64_t> currentFenceGap{}, previousFenceGap{}, queueWaitCount{};
		std::atomic<bool> timingValid{ false }, amdCacheActive{ false };
		std::atomic<uint32_t> activeSamplingLayout{ 0 }, amdRayRegenerationMask{ 0 };
		std::atomic<uint32_t> amdCacheFrames{ 0 }, spatialEntries{ 0 }, cacheSampleMode{ 0 };
		std::atomic<uint64_t> cacheAllocationBytes{ 0 };
		std::atomic<bool> amdFrozen{ false };
		std::array<std::atomic<uint32_t>, 4> cacheCounters{};

		State(const GraphicsBackend& value, std::shared_ptr<const Programs> compiled) :
			backend(value), programs(std::move(compiled)), pipeline(programs->visibility) {}
		~State()
		{
			if (early && early->readyValue && !GpuFenceRetired(early->fence.get(), early->readyValue)) {
				const auto dependency = FencePoint(early->fence.get(), early->readyValue);
				RetireAfterFences(std::move(early), backend.d3d12Device, { dependency });
			}
			for (auto& slot : slots) {
				if (slot && slot->readyValue && !GpuFenceRetired(slot->ready.fence12.get(), slot->readyValue)) {
					const auto dependency = FencePoint(slot->ready.fence12.get(), slot->readyValue);
					RetireAfterFences(std::move(slot), backend.d3d12Device, { dependency });
				}
			}
		}

		uint64_t TrackedBytes() const
		{
			uint64_t bytes = weatherField.bytes + (radiance ? radiance->bytes : 0);
			std::array<const RadianceHistory*, kSlotCount> counted{};
			size_t count = 0;
			for (const auto& slot : slots) {
				if (!slot)
					continue;
				bytes += slot->allocationBytes;
				if (slot->radiance && slot->radiance != radiance && !std::ranges::contains(counted, slot->radiance.get())) {
					bytes += slot->radiance->bytes;
					counted[count++] = slot->radiance.get();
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
				State* owner;
				~Finish() { owner->Complete(); }
			} finish{ this };
			if (retired.load(std::memory_order_acquire) || programs != ProgramCache().ready.load(std::memory_order_acquire))
				return;
			std::shared_ptr<Frame>* attempted = nullptr;
			try {
				const bool requestedTraversal = mode != kPrimaryDiagnosticClear;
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
				const bool traversal = requestedTraversal && pipeline && (scene || characters);
				if (requestedTraversal && !traversal)
					++unavailable;
				std::shared_ptr<Frame>* available = nullptr;
				unsigned bestRank = 0, leased = 0, executing = 0;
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
						if (slot->pendingCacheMode && slot->cacheReadback) {
							const D3D12_RANGE read{ 0, 16 };
							const D3D12_RANGE written{};
							void* mapped = nullptr;
							if (SUCCEEDED(slot->cacheReadback->Map(0, &read, &mapped))) {
								const auto count = slot->pendingCacheMode == uint32_t(NativeRays::RadianceCacheMode::AmdFsr) ? 2u : 4u;
								for (uint32_t i = 0; i < count; ++i)
									cacheCounters[i].store(static_cast<const uint32_t*>(mapped)[i], std::memory_order_relaxed);
								cacheSampleMode.store(slot->pendingCacheMode, std::memory_order_release);
								slot->cacheReadback->Unmap(0, &written);
							}
							slot->pendingCacheMode = 0;
						}
					}
					if (slot && slot->timingPending && slot->readyValue &&
						FenceValueCompleted(true, slot->ready.fence12->GetCompletedValue(), slot->readyValue)) {
						timingValid.store(false, std::memory_order_release);
						const auto sampled = slot->gpu.ReadRetired([&](auto ms) {
							timedFrame = slot->timingFrame;
							listMs = ms(0, 7);
							lastGpuMs = ms(1, 6);
							rayMs = ms(2, 3);
							cacheMs = ms(1, 2) + ms(3, 4);
							reconstructionMs = ms(4, 5);
							compositeMs = ms(5, 6);
							TracyPlot("NativeVisibility.commandListGpuMs", listMs.load());
							TracyPlot("NativeVisibility.gpuMs", lastGpuMs.load());
							TracyPlot("NativeVisibility.RayGpuMs", rayMs.load());
							TracyPlot("NativeVisibility.CacheGpuMs", cacheMs.load());
							TracyPlot("NativeVisibility.ReconstructionGpuMs", reconstructionMs.load());
							TracyPlot("NativeVisibility.CompositeGpuMs", compositeMs.load());
						});
						timingValid.store(sampled, std::memory_order_release);
						slot->timingPending = false;
					}
					if (slot && slot.use_count() != 1) {
						++leased;
						continue;
					}
					if (slot && !GpuFenceRetired(slot->ready.fence12.get(), slot->readyValue)) {
						++executing;
						continue;
					}
					const bool match = slot && slot->extent == camera.renderExtent && slot->format == format && slot->traversal == traversal;
					const bool prefetched = match && early && early->target && early->target.get() == slot->visibility.get();
					const unsigned rank = prefetched ? 4u : match ? 3u : slot ? 2u : 1u;
					if (rank > bestRank) {
						bestRank = rank;
						available = &slot;
					}
				}
				TracyPlot("NativeVisibility.LeasedSlots", int64_t(leased));
				TracyPlot("NativeVisibility.ExecutingSlots", int64_t(executing));
				if (camera.historyReset)
					exposureIdentity.reset();
				// Only explicit diagnostics may publish a clear. A world miss must
				// leave the last display color and exposure untouched.
				if ((!traversal && mode == kPrimaryRendered) || !available) {
					// Only in-flight slots still need these pose leases. Retaining
					// them across a gap can exhaust the character preparation pool.
					temporalCurrent.reset();
					temporalIdentity.reset();
					if (!traversal && mode == kPrimaryRendered)
						return;
					++slotDeferred;
					TracyPlot("NativeVisibility.SlotMisses", int64_t(slotDeferred.load()));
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
						TracyPlot("NativeVisibility.SlotBudgetMissFrame", int64_t(camera.identity.frame));
						++slotDeferred;
						return;
					}
				}
				if (traversal && !early && !earlyUnavailable && (programs->prepared.load(std::memory_order_acquire) & StaticOverlap)) {
					try {
						early = std::make_shared<StaticTraversal>(device, backend.commandQueue->GetDesc().Type, programs->early);
					} catch (const std::exception& e) {
						earlyUnavailable = true;
						logger::warn("[NativeVisibility] Static traversal allocator unavailable: {}", e.what());
					}
				}
				frame->readyValue = 0; // Slot ownership and prior producer completion were checked above.
				frame->scene = traversal ? std::move(scene) : nullptr;
				frame->characters = traversal ? std::move(characters) : nullptr;
				// Particle snapshots can outlive both geometry inputs. Only the accepted
				// scene or character publication can supply a texture and history scope.
				const auto frameScope = frame->scene ? frame->scene->scope : (frame->characters ? frame->characters->scope : 0u);
				const auto geometry = frame->scene ? frame->scene->renderGeometry : nullptr;
				// Advance history only on successful submission. Each slot retains
				// its own previous pose until its GPU work retires.
				const bool continuous = temporalIdentity && temporalIdentity->generation == camera.identity.generation &&
					camera.identity.frame - temporalIdentity->frame == 1u && camera.historyValid;
				frame->previousCharacters = continuous && frame->characters && temporalCurrent &&
					temporalCurrent->scope == frameScope ? temporalCurrent : nullptr;
				auto dynamicBindings = CollectDynamicBindings(geometry.get(), frame->characters.get(), frame->previousCharacters.get());
				std::array<uint32_t, 8> winterIndices;
				winterIndices.fill(UINT32_MAX);
				std::array<uint32_t, 3> winterDefaults;
				winterDefaults.fill(UINT32_MAX);
				if (traversal && mode == kPrimaryRendered && lighting.winter.options[2] > 0.0f) {
					dynamicBindings.textures.IndexExisting();
					for (size_t i = 0; i < lighting.winter.textures.size(); ++i)
						winterIndices[i] = dynamicBindings.textures.Add(lighting.winter.textures[i], i != 0 && i != 3);
					constexpr std::array names{ "shaders\\snowcover\\default\\main.dds", "shaders\\snowcover\\default\\main_n.dds",
						"shaders\\snowcover\\default\\main_rmaos.dds" };
					for (size_t i = 0; i < names.size(); ++i)
						winterDefaults[i] = dynamicBindings.textures.Add(names[i], i != 0);
				}
				std::vector<std::array<uint32_t, 2>> particleTextures;
				if (traversal && mode == kPrimaryRendered && frame->particleLoads && pipeline->composite.HasParticles() &&
					lighting.particles && lighting.particles->scope == frameScope) {
					dynamicBindings.textures.IndexExisting();
					for (const auto& emitter : lighting.particles->emitters)
						particleTextures.push_back({ dynamicBindings.textures.Add(emitter.texture, emitter.paletteFlags != 0 || emitter.distortion),
							dynamicBindings.textures.Add(emitter.palette, false) });
				}
				EnvironmentConstants environment;
				environment.textures.fill(UINT32_MAX);
				environment.waterNormals.fill(UINT32_MAX);
				if (traversal && mode == kPrimaryRendered) {
					const auto& source = lighting.environment;
					auto& textures = dynamicBindings.textures;
					textures.IndexExisting();
					environment.disc = source.disc;
					environment.discModes = source.discModes;
					environment.tint = source.tint;
					environment.sky = source.sky;
					environment.starBasis = source.starBasis;
					environment.sunGlare = source.sunGlare;
					environment.moonGlare = source.moonGlare;
					environment.skyTuning = source.skyTuning;
					environment.waterMultiplier = source.waterMultiplier;
					environment.submergedColor = source.submergedColor;
					environment.submergedRange = source.submergedRange;
					environment.waterMotion = source.waterMotion;
					environment.flowGrid[3] = source.waterTime;
					if (const auto& grid = source.flow; grid && textures.usesWaterFlow) {
						static_assert(NativeRays::WaterFlowGrid::Side == 5);
						environment.flowGrid = { float(grid->left), float(grid->bottom), float(grid->Side), source.waterTime };
						environment.waterNormals[3] = textures.Add(source.flowNormal, true);
						for (size_t i = 0; i < grid->paths.size(); ++i)
							environment.flowCells[i / 4][i % 4] = textures.Add(grid->paths[i], true);
					}
					for (size_t i = 0; i < source.waterNormals.size(); ++i)
						environment.waterNormals[i] = textures.Add(source.waterNormals[i], true);
					for (size_t i = 0; i < source.textures.size(); ++i)
						environment.textures[i] = textures.Add(source.textures[i], false);
					const auto count = std::min(source.clouds.size(), environment.clouds.size());
					environment.sky[3] = float(count);
					for (size_t i = 0; i < count; ++i) {
						const auto& layer = source.clouds[i];
						environment.clouds[i] = { layer.color, layer.uv, {
							textures.Add(layer.texture, false), textures.Add(layer.previous, false), std::bit_cast<uint32_t>(layer.blend), 0 } };
					}
				}
				NativeTextures::DiffuseSnapshot diffuse;
				if (traversal && frameScope && resolveDiffuse && !dynamicBindings.textures.paths.empty()) {
					if (mode >= kPrimaryRendered)
						diffuse = resolveDiffuse(dynamicBindings.textures.paths, frameScope);
					else if (mode == kPrimaryDiagnosticTextured) {
						auto paths = dynamicBindings.textures.paths;
						for (size_t i = 0; i < paths.size(); ++i)
							if (dynamicBindings.textures.linear[i])
								paths[i].clear();
						diffuse = resolveDiffuse(paths, frameScope);
					}
					else if (!dynamicBindings.alphaPaths.empty()) {
						// Keep descriptor indices stable without requesting unrelated diffuse textures.
						std::vector<std::string> coveragePaths(dynamicBindings.textures.paths.size());
						for (const auto index : dynamicBindings.alphaPaths)
							coveragePaths[index] = dynamicBindings.textures.paths[index];
						diffuse = resolveDiffuse(coveragePaths, frameScope);
					}
				}
				if (frame->descriptorGeometry != geometry || frame->dynamicDescriptors || frame->characters || frame->diffuseTextures != diffuse || frame->linearTextures != dynamicBindings.textures.linear)
					WriteGeometryDescriptors(device, *frame, geometry, std::move(diffuse), frame->characters, dynamicBindings);
				// Resolve each channel after residency is known, like SnowCover::LoadTextures.
				// Keep requesting the configured paths even while a fallback is visible.
				const auto winterReady = [&](uint32_t index) {
					return index < frame->diffuseTextures.size() && frame->diffuseTextures[index];
				};
				for (size_t i = 0; i < winterDefaults.size(); ++i) {
					if (!winterReady(winterIndices[i]))
						winterIndices[i] = winterDefaults[i];
					if (!winterReady(winterIndices[i + 3]))
						winterIndices[i + 3] = winterIndices[i];
				}
				// Native SRVs decode sRGB but never premultiply. Carry the DDS
				// authoring convention alongside each independent NiAlpha mode.
				const auto alphaMode = [&](uint32_t index) {
					return index < frame->diffuseTextures.size() && frame->diffuseTextures[index] ?
						frame->diffuseTextures[index]->alphaMode & 7u : 0u;
				};
				for (size_t i = 0; i < environment.disc.size(); ++i)
					environment.discModes[i] |= alphaMode(environment.textures[i]) << 20u;
				for (size_t i = 0; i < size_t(environment.sky[3]); ++i) {
					auto& layer = environment.clouds[i];
					layer.uv[3] = float(alphaMode(layer.textures[0]) | (alphaMode(layer.textures[1]) << 3u));
				}
				frame->radiance.reset();
				if (traversal && mode == kPrimaryRendered) {
					const bool amdMode = lighting.radianceCache == NativeRays::RadianceCacheMode::AmdFsr;
					const bool retryHistory = radiance && radiance->retryAfter &&
						!Util::QpcDeadlinePending(Util::GetQpcTicks(), radiance->retryAfter) &&
						Stats::availableBytes.load(std::memory_order_relaxed) >= radiance->requestedHistoryBytes;
					if (retryHistory || !radiance || radiance->extent != camera.renderExtent || radiance->cacheRequested != lighting.radianceCache ||
						radiance->layoutKey != lighting.sampling.PackLayout() || radiance->regenerationRequested != lighting.amdRayRegeneration ||
						radiance->filterEnabled != lighting.nativeReconstruction ||
						(amdMode && radiance->cacheTuning[3] != lighting.cacheTuning[3]) ||
						(lighting.UsesSpatialCache() && radiance->requestedLogCapacity != lighting.cacheLogSize) ||
						(lighting.radianceCache != NativeRays::RadianceCacheMode::Off && radiance->resetSerial != lighting.cacheReset &&
							(!radiance->cacheBytes || (radiance->amdCache && radiance->amdCache->failed)))) {
						radiance.reset();
						const auto tracked = TrackedBytes();
						try {
							radiance = CreateRadianceHistory(device, camera.renderExtent, tracked, lighting.radianceCache, lighting.sampling, lighting.amdRayRegeneration, lighting.nativeReconstruction, lighting.rayTuning, lighting.cacheTuning, lighting.cacheLogSize);
						} catch (const std::exception&) {
							// Raw native lighting remains available under memory pressure.
						}
					}
					if (radiance) {
						const auto changed = [](const auto& a, const auto& b) {
							for (size_t i = 0; i < 3; ++i)
								if (std::abs(a[i] - b[i]) > 0.1f + 0.5f * std::max(std::abs(a[i]), std::abs(b[i])))
									return true;
							return false;
						};
						// Invalidate samples in place when only shader constants changed.
						const bool tuningChanged = radiance->rayTuning != lighting.rayTuning ||
							(lighting.radianceCache != NativeRays::RadianceCacheMode::Off && radiance->cacheTuning != lighting.cacheTuning);
						radiance->rayTuning = lighting.rayTuning;
						radiance->cacheTuning = lighting.cacheTuning;
						if (tuningChanged)
							radiance->valid = radiance->previousValid = radiance->cachePreviousValid = false;
						const bool resetCache = tuningChanged || radiance->resetSerial != lighting.cacheReset ||
							changed(lighting.sunColor, radiance->lastSun) || changed(lighting.ambient, radiance->lastAmbient);
						radiance->lastSun = lighting.sunColor;
						radiance->lastAmbient = lighting.ambient;
						radiance->resetSerial = lighting.cacheReset;
						if (resetCache && radiance->cacheRequested != NativeRays::RadianceCacheMode::Off) {
							radiance->cacheInitialized = false;
							radiance->valid = false;
							if (radiance->amdCache) {
								radiance->amdCache->reset = true;
								radiance->amdCache->frames = 0;
							}
						}
					}
					if (radiance && radiance->bytes)
						frame->radiance = radiance;
					if (radiance && (!radiance->identity || *radiance->identity != camera.identity)) {
						radiance->previousValid = radiance->valid && radiance->identity && radiance->scope == frameScope && radiance->transportTuning == lighting.transportTuning &&
							radiance->samplingKey == (lighting.sampling.Pack() | (uint32_t(lighting.radianceCache) << 16)) &&
							NativeRays::ConsecutiveRadianceFrame(radiance->identity->frame, radiance->identity->generation,
								camera.identity.frame, camera.identity.generation, camera.historyValid);
						const auto geometryRevision = frame->scene ? frame->scene->geometryRevision : 0ull;
						radiance->cachePreviousValid = radiance->previousValid && radiance->geometryRevision == geometryRevision;
						// Clear before the low 24 bits of the claim epoch wrap to zero.
						if (((camera.identity.frame + 1u) & 0x00ffffffu) <= 1u)
							radiance->cacheInitialized = false;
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
				const bool cacheOverlay = lighting.cacheOverlay && frame->radiance &&
					(frame->radiance->cache[0] || (frame->radiance->amdCache && !frame->radiance->amdCache->failed));
				frame->exposure = nullptr;
				const bool requestedExposure = traversal && mode == kPrimaryRendered && lighting.eyeAdaptation && !cacheOverlay && pipeline->composite.HasExposure();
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
				// Exposure is a scene scalar. A missing image breaks reprojection,
				// but should not snap brightness straight to the metered target.
				const bool exposureContinuous = frame->exposure && exposureIdentity &&
					exposureScope == frameScope && exposureIdentity->generation == camera.identity.generation &&
					NativeComposite::FrameAfter(camera.identity.frame, exposureIdentity->frame);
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
				auto nextWeather = weatherField;
				frame->weatherField = nullptr;
				if (!traversal || !frame->scene || !lighting.weatherField.side)
					nextWeather = {};
				const bool seedGlints = traversal && !pipeline->glintNoiseReady.load(std::memory_order_acquire);
				DX::ThrowIfFailed(frame->allocator->Reset());
				DX::ThrowIfFailed(frame->commands->Reset(frame->allocator.get(), nullptr));
				auto* commands = frame->commands.get();
				if (traversal)
					frame->gpu.Mark(commands, 0);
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
					// Queue order and the early UAV barrier make each hit available to
					// the same pixel without blocking the CPU on GPU completion.
					if (mode == kPrimaryRendered && early && early->Matches(camera, frame->scene, frame->visibility.get())) {
						constants.guideFlags |= kNativeStaticVisibilityReady;
						++staticReuses;
					}
					constants.guidePadding[0] = camera.identity.frame;
					constants.guidePadding[1] = lighting.sampling.Pack();
					constants.rayTuning = lighting.rayTuning;
					constants.transportTuning = lighting.transportTuning;
					std::copy_n(lighting.exposureTuning.begin(), 4, constants.exposureSettings.begin());
					constants.exposureTemporal = { lighting.exposureTuning[4], std::clamp(camera.temporal.frameTimeMs * 0.001f, 0.f, 0.25f),
						exposureContinuous ? 1.f : 0.f, lighting.exposureTuning[5] };
					std::copy_n(lighting.cacheTuning.begin(), 4, constants.cacheTuning.begin());
					activeSamplingLayout.store(0, std::memory_order_relaxed);
					if (frame->radiance) {
						if (frame->radiance->scratch) {
							constants.guideFlags |= kNativeReconstruct;
							if (!cacheOverlay && pipeline->composite.HasLighting())
								constants.guideFlags |= kNativeCompositeLighting;
							if (lighting.nativeReconstruction)
								constants.guideFlags |= kNativeFilterEnabled;
							constants.guidePadding[2] = lighting.sampling.PackLayout();
							activeSamplingLayout.store(constants.guidePadding[2], std::memory_order_relaxed);
							if (frame->radiance->history[0] && frame->radiance->previousValid && camera.historyValid)
								constants.guideFlags |= kNativeRadianceHistoryValid;
						}
						if (auto* amd = frame->radiance->amdCache.get(); amd && !amd->failed) {
							amd->SetOrigin(camera.entry.posAdjust.x, camera.entry.posAdjust.y, camera.entry.posAdjust.z,
								frame->radiance->scope, camera.identity.generation, !camera.historyValid, lighting.cacheTuning[5]);
							constants.amdCacheOrigin = amd->origin;
							constants.guideFlags |= kNativeAmdCacheEnabled;
							const bool warmed = amd->frames >= std::max(1u, uint32_t(lighting.cacheTuning[4]));
							if (lighting.amdCacheMode != 2u || !warmed)
								constants.guideFlags |= kNativeAmdCacheTrain;
							if (lighting.amdCacheMode != 1u && warmed)
								constants.guideFlags |= kNativeAmdCachePredict;
						}
						if (lighting.UsesSpatialCache() && frame->radiance->cache[0] && frame->radiance->cache[1]) {
							constants.guideFlags |= kNativeCacheEnabled | (frame->radiance->logCapacity << kNativeCacheLogShift);
							if (frame->radiance->cacheInitialized && frame->radiance->cachePreviousValid && camera.historyValid)
								constants.guideFlags |= kNativeCachePreviousValid;
						}
					}
					frame->pendingCacheMode = 0;
					if (cacheOverlay)
						constants.guideFlags |= kNativeCacheOverlay;
					if (lighting.measureCache && (constants.guideFlags & (kNativeCacheEnabled | kNativeAmdCacheEnabled)) &&
						camera.identity.frame % 30u == 0u) {
						if (!frame->cacheReadback) {
							const auto desc = CD3DX12_RESOURCE_DESC::Buffer(16);
							const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
							if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
								D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(frame->cacheReadback.put()))))
								frame->cacheReadback = nullptr;
						}
						if (frame->cacheReadback)
							constants.guideFlags |= kNativeCacheMeasure;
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
					constants.environment = environment;
					const auto& vf = globals::features::vanillaFresnel.settings;
					const auto& em = globals::features::extendedMaterials.settings;
					constants.fresnelBase = { float(vf.Enable), vf.MinF0, vf.BaseF0Multiplier, vf.SpecularRoughnessBlend };
					constants.fresnelEnvironment = { vf.RoughnessMultiplier, vf.CubemapToF0Multiplier,
						vf.ComplexMaterialF0Multiplier, float(vf.EnableEyeSpecialHandling) };
					constants.materialOptions = { em.EnableComplexMaterial, em.EnableParallax, em.EnableTerrain,
						(em.EnableHeightBlending ? 1u : 0u) | (em.EnableShadows ? 2u : 0u) | (em.EnableParallaxWarpingFix ? 4u : 0u) };
					const auto& pbr = globals::features::truePBR.settings;
					const auto foliage = globals::features::foliageLighting.GetCommonBufferData();
					constants.materialLighting = { pbr.EnableMicroShadows ? std::clamp(pbr.MicroShadowStrength, 0.f, 1.f) : 0.f,
						float(foliage.EnableFoliageScattering), foliage.EnableFoliageAmbientBoost ? foliage.FoliageAmbientAmount : 0.f,
						float(foliage.EnableFoliageAmbientFlip) };
					auto& sss = globals::features::subsurfaceScattering;
					// With no raw signals the primary pass still shades every pixel.
					// Hand only opaque skin to the existing diffusion and composition passes.
					if (sss.nativeDiffusionEnabled && mode == kPrimaryRendered && !cacheOverlay && pipeline->composite.HasLighting())
						constants.guideFlags |= kNativeCompositeLighting;
					if (sss.nativeDiffusionEnabled && (constants.guideFlags & kNativeCompositeLighting)) {
						auto& cfg = sss.settings;
						auto& cb = constants.diffusion;
						// The DX11 blur pass is suppressed. Reuse its kernel generation
						// without creating a raster shader, texture or constant buffer.
						if (cfg.SSMode == 0) {
							if (sss.updateKernels) {
								sss.CalculateKernel(cfg.BaseProfile, sss.blurCBData.BaseKernel);
								sss.CalculateKernel(cfg.HumanProfile, sss.blurCBData.HumanKernel);
								sss.updateKernels = false;
							}
							cb.BaseKernel = sss.blurCBData.BaseKernel;
							cb.HumanKernel = sss.blurCBData.HumanKernel;
						}
						cb.BaseProfile = float4{ cfg.BaseProfile.BlurRadius, cfg.BaseProfile.Thickness, 0, 0 };
						cb.HumanProfile = float4{ cfg.HumanProfile.BlurRadius, cfg.HumanProfile.Thickness, 0, 0 };
						cb.BurleySamples = std::clamp(uint32_t(cfg.BurleySamples), 1u, 64u);
						cb.ScatterMode = cfg.SSMode == 0 ? uint32_t(std::clamp(cfg.ScatterMode, 0, 2)) : 1u;
						cb.pad = cfg.SSMode == 0 ? 1u : 2u;  // 0 disabled, 1 separable, 2 Burley
						cb.MeanFreePathBase = cfg.MeanFreePathBase;
						cb.MeanFreePathHuman = cfg.MeanFreePathHuman;
					}
					constants.weather = lighting.weather;
					if (frame->scene && lighting.weatherField.side) {
						constants.field = nextWeather.Prepare(device, TrackedBytes(), lighting.weatherField, camera, frame->scene->scope);
						frame->weatherField = nextWeather.buffer;
					}
					constants.winterAngles = lighting.winter.angles;
					constants.winterClimate = lighting.winter.climate;
					constants.winterMap = lighting.winter.mapTransform;
					constants.winterMainTint = lighting.winter.mainTint;
					constants.winterAltTint = lighting.winter.altTint;
					constants.winterOptions = lighting.winter.options;
					constants.winterTextureIndices = winterIndices;
					const auto publishedGrid = lighting.inventory ? lighting.inventory->nativeGrid : nullptr;
					if (!lightGridSerial || lightGrid != publishedGrid) {
						lightGrid = publishedGrid;
						++lightGridSerial;
					}
					static const auto emptyGrid = NativeRays::BuildLightGrid({});
					const auto& grid = lightGrid ? *lightGrid : emptyGrid;
					clusteredLights.store(grid.lights, std::memory_order_relaxed);
					clusterOverflow.store(grid.overflow, std::memory_order_relaxed);
					overfullCells.store(grid.overfullCells, std::memory_order_relaxed);
					TracyPlot("NativeRays.ClusterReplacements", int64_t(grid.replacements));
					bool copyDistortion = false;
					if (!particleTextures.empty()) {
						std::vector<uint32_t> effectWords;
						const bool distortion = !cacheOverlay && std::ranges::any_of(lighting.particles->emitters,
							[](const auto& emitter) { return emitter.distortion; });
						if (distortion && !frame->distortionSource) {
							const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(format, constants.width, constants.height, 1, 1);
							const auto bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
							const auto tracked = TrackedBytes();
							const auto allowance = VideoMemoryBudget{}.Query(device, tracked).effectiveBytes;
							D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ format };
							if (bytes && tracked < allowance && bytes <= allowance - tracked &&
								SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
								(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD)) {
								try {
									frame->distortionSource = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc,
										D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"NativeComposite::DistortionSource");
									if (frame->distortionSource) frame->allocationBytes += bytes;
								} catch (const std::exception&) {
									// Retain the emitter's authored blend when a scene copy cannot fit.
								}
							}
						}
						if (distortion && frame->distortionSource) {
							// One descriptor after all material SRVs. It is not a material and
							// must never be addressed through the diffuse readiness buffer.
							const size_t index = kImageUavCount + std::max<size_t>(1, constants.geometryBufferCount) +
								std::max<size_t>(1, constants.diffuseCount);
							auto handle = frame->descriptors->GetCPUDescriptorHandleForHeapStart();
							handle.ptr += index * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
							device->CreateShaderResourceView(frame->distortionSource.get(), nullptr, handle);
						}
						try {
							copyDistortion = AppendParticles(effectWords, constants, *lighting.particles, particleTextures, distortion && bool(frame->distortionSource));
							const auto bytes = effectWords.size() * sizeof(uint32_t);
							if (bytes && (!frame->effectTiles || frame->effectTiles->GetDesc().Width < bytes)) {
								const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
								const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
								const auto tracked = TrackedBytes();
								const auto limit = VideoMemoryBudget{}.Query(device, tracked).effectiveBytes;
								if (allocation && tracked < limit && allocation <= limit - tracked) {
									auto upload = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD,
										CD3DX12_RESOURCE_DESC::Buffer(allocation), D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeComposite::EffectTiles");
									if (upload) {
										frame->effectTiles = std::move(upload);
										frame->allocationBytes = frame->allocationBytes - frame->effectAllocation + allocation;
										frame->effectAllocation = allocation;
									}
								}
							}
							if (bytes && frame->effectTiles && frame->effectTiles->GetDesc().Width >= bytes) {
								Util::WriteNativeUpload(frame->effectTiles.get(), effectWords.data(), bytes);
								TracyPlot("NativeComposite.EffectUploadBytes", int64_t(bytes));
							} else {
								constants.padding[2] = 0;
							}
						} catch (const std::exception&) {
							// Particle memory pressure must not discard this frame's world rendering.
							constants.padding[2] = 0;
						}
						TracyPlot("NativeComposite.EffectUploadDeferred", int64_t(!effectWords.empty() && !constants.padding[2]));
					}
					UploadLightGrid(*frame, device, TrackedBytes(), grid, lightGridSerial, lighting.shadowPolicy, lighting.environment, constants.environment);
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
						commands->SetComputeRootUnorderedAccessView(24, pipeline->glintNoise->GetGPUVirtualAddress());
						commands->SetComputeRootUnorderedAccessView(25, frame->weatherField ? frame->weatherField->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(23, frame->exposure ? frame->exposure->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(11, history && history->scratch ? history->scratch->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(12, history && history->history[0] ? history->history[history->current ^ 1u]->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(13, history && history->history[0] ? history->history[history->current]->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(14, history && history->cache[0] ?
							history->cache[history->current ^ 1u]->GetGPUVirtualAddress() : fallback);
						commands->SetComputeRootUnorderedAccessView(15, history && history->cache[0] ?
							history->cache[history->current]->GetGPUVirtualAddress() : fallback);
						for (uint32_t i = 0; i < NativeRays::AmdRadianceCache::Count; ++i)
							commands->SetComputeRootUnorderedAccessView(16 + i, amd ? amd->buffers[i]->GetGPUVirtualAddress() : fallback);
					};
					bindRays();
					auto* rr = history && history->regeneration ? history->regeneration.get() : nullptr;
					// Queue ordering publishes one immutable 128x128 table to all
					// ray, diagnostic, reconstruction and cache-recovery dispatches.
					if (seedGlints) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(pipeline->glintNoise.get());
						commands->ResourceBarrier(1, &ordered);
						commands->SetComputeRoot32BitConstant(22, 8u, 0);
						Pipeline::Compute(commands, pipeline->clearCaches.get(), Pipeline::kGlintSide, Pipeline::kGlintSide);
						commands->ResourceBarrier(1, &ordered);
					}
					const uint32_t rrMask = rr ? rr->ActiveMask() : 0u;
					commands->SetComputeRoot32BitConstant(22, rrMask, 0);
					amdRayRegenerationMask.store(0, std::memory_order_relaxed);
					const bool collectCache = (constants.guideFlags & kNativeCacheMeasure) != 0u;
					const auto readCache = [&](ID3D12Resource* resource, uint64_t offset, uint64_t bytes) {
						const auto startCopy = CD3DX12_RESOURCE_BARRIER::Transition(resource,
							D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
						commands->ResourceBarrier(1, &startCopy);
						commands->CopyBufferRegion(frame->cacheReadback.get(), 0, resource, offset, bytes);
						const auto endCopy = CD3DX12_RESOURCE_BARRIER::Transition(resource,
							D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
						commands->ResourceBarrier(1, &endCopy);
						frame->pendingCacheMode = uint32_t(lighting.radianceCache);
					};
					if (!lighting.measureCache || !history || !history->cacheBytes)
						cacheSampleMode.store(0u, std::memory_order_relaxed);
					cacheAllocationBytes.store(history ? history->cacheBytes : 0u, std::memory_order_relaxed);
					spatialEntries.store(history && history->cache[0] ? 1u << history->logCapacity : 0u, std::memory_order_relaxed);
					amdFrozen.store(amd && !(constants.guideFlags & kNativeAmdCacheTrain), std::memory_order_relaxed);
					amdCacheActive.store(false, std::memory_order_relaxed);
					amdCacheFrames.store(amd ? amd->frames : 0u, std::memory_order_relaxed);
					if (history) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
					}

					frame->gpu.Mark(commands, 1);
					uint32_t clearFlags = amd ? 4u : 0u;
					if (lighting.UsesSpatialCache() && history && history->cache[0] && (!history->cacheInitialized || collectCache))
						clearFlags |= history->cacheInitialized ? 2u : 1u;
					if (clearFlags) {
						commands->SetComputeRoot32BitConstant(22, clearFlags, 0);
						const bool full = (clearFlags & 1u) != 0u;
						Pipeline::Compute(commands, pipeline->clearCaches.get(), full ? 256u : 1u,
							full ? (1u << history->logCapacity) / 256u : 1u);
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
						commands->SetComputeRoot32BitConstant(22, rrMask, 0);
					}
					const auto& field = constants.field;
					if (field.center[3] || field.shape[3]) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(frame->weatherField.get());
						commands->ResourceBarrier(1, &ordered);
						const auto n = field.shape[0];
						if (field.center[3]) {
							pipeline->Dispatch(commands, n * 2u, n * 2u * uint32_t(field.center[3]), PrimaryPass::WeatherDepth);
							commands->ResourceBarrier(1, &ordered);
						}
						if (field.shape[3]) {
							Pipeline::Compute(commands, pipeline->weatherUpdate.get(), n, n * field.shape[3]);
							commands->ResourceBarrier(1, &ordered);
						}
					}
					frame->gpu.Mark(commands, 2);
					pipeline->Dispatch(commands, camera.renderExtent.width, camera.renderExtent.height,
						mode == kPrimaryRendered ? PrimaryPass::Visibility : PrimaryPass::Diagnostic);
					frame->gpu.Mark(commands, 3);
					if (amd) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
						if (collectCache) readCache(amd->buffers[NativeRays::AmdRadianceCache::Counters].get(), 0, 8);
						const bool dispatchedCache = amd->Dispatch(commands,
							(constants.guideFlags & kNativeAmdCacheTrain) != 0u,
							(constants.guideFlags & kNativeAmdCachePredict) != 0u);
						if (!dispatchedCache)
							logger::warn("[NativeRays] AMD radiance cache dispatch failed; recovering native samples");
						commands->ResourceBarrier(1, &ordered);
						bindRays(); // FidelityFX owns command-list state during dispatch.
						amdCacheActive.store(dispatchedCache, std::memory_order_relaxed);
						amdCacheFrames.store(amd->frames, std::memory_order_relaxed);
						if ((constants.guideFlags & kNativeAmdCachePredict) != 0u) {
							commands->SetComputeRoot32BitConstant(22, dispatchedCache ? 1u : 0u, 0);
							pipeline->amdApply->Dispatch(commands, camera.renderExtent.width, camera.renderExtent.height);
							commands->SetComputeRoot32BitConstant(22, rrMask, 0);
							commands->ResourceBarrier(1, &ordered);
						}
					}
					if (collectCache && history && history->cache[0])
						readCache(history->cache[history->current].get(), (1ull << history->logCapacity) * kNativeCacheRecordBytes, 16);
					frame->gpu.Mark(commands, 4);
					uint32_t rrSuccess = 0;
					if (rrMask) {
						const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
						commands->ResourceBarrier(1, &ordered);
						commands->SetComputeRoot32BitConstant(22, rrMask, 0);
						Pipeline::Compute(commands, pipeline->packRR.get(), camera.renderExtent.width, camera.renderExtent.height);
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
						Pipeline::Compute(commands, pipeline->reconstruct.get(), camera.renderExtent.width, camera.renderExtent.height);
					}
					frame->gpu.Mark(commands, 5);
					if (constants.guideFlags & kNativeCompositeLighting)
						pipeline->composite.ComposeLighting(commands, constants.width, constants.height, constants.diffusion.pad == 1u);
					// Lighting and reconstruction are complete. Reuse the root signature
					// and replace only the grid SRV for screen-space effects.
					if (constants.padding[2]) {
						commands->SetComputeRootShaderResourceView(10, frame->effectTiles->GetGPUVirtualAddress());
						if (copyDistortion) {
							// Never read neighboring pixels from the UAV being composited.
							auto* source = frame->color->resource.get();
							auto* copy = frame->distortionSource.get();
							D3D12_RESOURCE_BARRIER transitions[]{
								CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
								CD3DX12_RESOURCE_BARRIER::Transition(copy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)
							};
							commands->ResourceBarrier(2, transitions);
							commands->CopyResource(copy, source);
							for (auto& barrier : transitions) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
							commands->ResourceBarrier(2, transitions);
						}
					}
					if (!(constants.guideFlags & kNativeCacheOverlay))
						pipeline->composite.Record(commands, constants.width, constants.height,
							constants.padding[2] != 0, bool(frame->exposure), repeatExposure);
					frame->gpu.Mark(commands, 6);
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
				if (traversal)
					frame->gpu.Finish(commands);
				DX::ThrowIfFailed(commands->Close());
				const auto ready = frame->ready.Next();
				const auto consumerFenceValue = frame->consumed.Next();
				// Queue waits are dependencies. Time spent inside Wait() on the CPU
				// would measure enqueue cost, not the actual GPU stall.
				uint64_t previousGap = 0, currentGap = 0;
				if (frame->previousCharacters) {
					const auto& previous = *frame->previousCharacters;
					if (previous.readyFence) {
						const auto completed = previous.readyFence->GetCompletedValue();
						if (completed == UINT64_MAX)
							throw std::runtime_error("Native previous dynamic scene fence removed");
						if (completed < previous.readyValue) {
							previousGap = previous.readyValue - completed;
							DX::ThrowIfFailed(backend.commandQueue->Wait(previous.readyFence.get(), previous.readyValue));
						}
					}
				}
				if (frame->characters) {
					const auto& dynamic = *frame->characters;
					const auto completed = dynamic.readyFence->GetCompletedValue();
					if (completed == UINT64_MAX)
						throw std::runtime_error("Native dynamic scene fence removed");
					if (completed < dynamic.readyValue) {
						currentGap = dynamic.readyValue - completed;
						DX::ThrowIfFailed(backend.commandQueue->Wait(dynamic.readyFence.get(), dynamic.readyValue));
					}
				}
				ID3D12CommandList* lists[]{ commands };
				frame->readyValue = UINT64_MAX; // Submission owns the slot even if its following signal fails.
				backend.commandQueue->ExecuteCommandLists(1, lists);
				DX::ThrowIfFailed(backend.commandQueue->Signal(frame->ready.fence12.get(), ready));
				frame->readyValue = ready;
				weatherField = std::move(nextWeather);
				if (seedGlints) pipeline->glintNoiseReady.store(true, std::memory_order_release);
				if (frame->exposure) {
					exposureIdentity = camera.identity;
					exposureScope = frameScope;
				}
				if (frame->radiance) {
					frame->radiance->valid = true;
					frame->radiance->cacheInitialized = lighting.UsesSpatialCache() && bool(frame->radiance->cache[0]);
				}
				const unsigned queuedWaits = unsigned(previousGap != 0) + unsigned(currentGap != 0);
				queueWaitCount.fetch_add(queuedWaits, std::memory_order_relaxed);
				previousFenceGap = previousGap;
				currentFenceGap = currentGap;
				TracyPlot("DX12.Visibility.QueuedWaits", int64_t(queuedWaits));
				TracyPlot("DX12.Visibility.PreviousPoseFenceGap", int64_t(previousGap));
				TracyPlot("DX12.Visibility.CurrentPoseFenceGap", int64_t(currentGap));
				frame->timingFrame = camera.identity.frame;
				frame->timingPending = traversal && bool(frame->gpu.heap);
				// Track the exact accepted draw domains. Grid residency alone is
				// neither necessary nor sufficient for visibility of observed geometry.
				const auto* rigid = frame->scene.get();
				const auto* moving = frame->characters.get();
				submittedFrame = camera.identity.frame;
				submittedScope = frameScope;
				staticInstances = rigid ? uint32_t(rigid->inputs->geometry.size()) : 0u;
				staticBlas = rigid ? uint32_t(rigid->bottoms.size()) : 0u;
				staticBytes = rigid ? rigid->blasBytes : 0u;
				topBytes = rigid ? rigid->tlasBytes : 0u;
				staticTriangles = rigid ? rigid->inputs->triangles : 0u;
				prepared = rigid ? rigid->inputs->preparedShapes : 0u;
				observed = rigid ? rigid->inputs->observedShapes : 0u;
				duplicates = rigid ? rigid->inputs->duplicateShapes : 0u;
				dynamicInstances = moving ? uint32_t(moving->surfaces.size()) : 0u;
				rigidInstances = moving ? moving->rigidInstances : 0u;
				actorTriangles = moving ? moving->triangles : 0u;
				filterRequested = traversal && mode == kPrimaryRendered && lighting.nativeReconstruction;
				filterActive = traversal && frame->radiance && frame->radiance->filterEnabled && frame->radiance->history[0];
				historyRequired = radiance && mode == kPrimaryRendered ? radiance->requestedHistoryBytes : 0;
				if (!traversal) {
					clusteredLights = 0;
					clusterOverflow = 0;
					overfullCells = 0;
				}
				TracyPlot("DX12.Geometry.Prepared", int64_t(prepared.load()));
				TracyPlot("DX12.Geometry.Observed", int64_t(observed.load()));
				TracyPlot("DX12.Geometry.Duplicates", int64_t(duplicates.load()));
				TracyPlot("DX12.Geometry.DynamicInstances", int64_t(dynamicInstances.load()));
				if (traversal)
					++dispatched;
				else
					++clears;
				lastRevision.store(camera.revision, std::memory_order_relaxed);
				lastWidth.store(camera.renderExtent.width, std::memory_order_relaxed);
				lastHeight.store(camera.renderExtent.height, std::memory_order_relaxed);
				lastDomains.store((frame->scene ? kPrimaryStaticScene : 0u) | (frame->characters ? kPrimaryDynamicScene : 0u), std::memory_order_relaxed);
				lastBytes.store(TrackedBytes(), std::memory_order_relaxed);
				TracyPlot("NativeRays.TemporalHistoryAllocated", int64_t(radiance && radiance->history[0]));
				TracyPlot("NativeRays.ReconstructionBytes", int64_t(radiance ? radiance->bytes - radiance->cacheBytes : 0));
				TracyPlot("NativeRays.SpatialCacheBytes", int64_t(radiance ? radiance->cacheBytes : 0));
				Stats::SampleMemory(device);
				budgetAvailable.store(Stats::availableBytes.load(std::memory_order_relaxed), std::memory_order_relaxed);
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
					inputs.resetHistory = !continuous || previousCacheOverlay != cacheOverlay;
					previousCacheOverlay = cacheOverlay;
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
				temporalIdentity = camera.identity;
				mailbox = std::move(output);
				mailboxMode = mode;
				submittedIdentity = camera.identity;
				if (early && early->target && GpuFenceRetired(early->fence.get(), early->readyValue)) {
					early->target = nullptr;
					early->scene.reset();
				}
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

	void PrimaryVisibility::Reset()
	{
		if (auto previous = state.exchange({}, std::memory_order_acq_rel)) {
			previous->retired.store(true, std::memory_order_release);
			previous->completion.notify_all();
		}
	}

	void PrimaryVisibility::PrefetchStatic(std::shared_ptr<const NativeCameraSnapshot> snapshot,
		std::shared_ptr<const TopLevel> scene, DXGI_FORMAT format)
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current || !snapshot || !scene || !scene->acceleration || !scene->producerFence || !scene->inputs ||
			!snapshot->renderExtent.Valid() || format == DXGI_FORMAT_UNKNOWN || globals::game::quitGame ||
			current->busy.load(std::memory_order_acquire) || current->prefetchQueued.exchange(true, std::memory_order_acq_rel))
			return;
		const auto scheduler = DX12::PeekTaskScheduler();
		auto task = [current, snapshot = std::move(snapshot), scene = std::move(scene), format]() mutable {
			struct Finish {
				std::atomic<bool>& queued;
				~Finish() { queued.store(false, std::memory_order_release); }
			} finish{ current->prefetchQueued };
			if (current->retired.load(std::memory_order_acquire) || current->busy.load(std::memory_order_acquire) ||
				current->programs != ProgramCache().ready.load(std::memory_order_acquire) ||
				!FenceValueCompleted(true, scene->producerFence->GetCompletedValue(), scene->producerValue))
				return;
			const auto& camera = *snapshot;
			auto& early = current->early;
			if (!early || early->failed || current->submittedIdentity == camera.identity ||
				(early->readyValue && early->identity == camera.identity) ||
				!GpuFenceRetired(early->fence.get(), early->readyValue))
				return;
			early->target = nullptr;
			early->scene.reset();
			if (GpuDeviceRemoved(current->backend.d3d12Device.get()) ||
				!SameDevice(scene->acceleration.get(), current->backend.d3d12Device.get()))
				return;
			ZoneScopedN("NativeVisibility::PrefetchStatic");
			for (const auto& slot : current->slots) {
				if (!slot || !slot->traversal || !slot->visibility || slot->format != format ||
					slot->extent != camera.renderExtent || !GpuFenceRetired(slot->ready.fence12.get(), slot->readyValue))
					continue;
				// A presentation lease reads color and guides only. The previous DXR
				// producer must have retired and the final pass must own this slot.
				if (slot.use_count() != 1)
					continue;
				try {
					early->Submit(current->backend.commandQueue.get(), camera, std::move(scene), slot->visibility);
					++current->staticOffers;
				} catch (const std::exception& e) {
					early->failed = true;
					logger::warn("[NativeVisibility] Static overlap failed, retaining full traversal: {}", e.what());
				}
				return;
			}
			++current->staticSkips;
		};
		if (!scheduler || !scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, std::move(task))) {
			current->prefetchQueued.store(false, std::memory_order_release);
			++current->rejected;
		}
	}

	void PrimaryVisibility::Offer(const GraphicsBackend& backend, std::shared_ptr<const NativeCameraSnapshot> camera,
		std::shared_ptr<const TopLevel> scene, std::shared_ptr<const CharacterCasterFrame> characters,
		DXGI_FORMAT format, uint32_t mode, NativeTextures::DiffuseResolver diffuse, NativeRays::LightingInputs lighting)
	{
		if (!camera || !camera->renderExtent.Valid() || mode == kPrimaryDiagnosticOff || mode > kPrimaryDiagnosticLayers || format == DXGI_FORMAT_UNKNOWN ||
			!backend.commandQueue || !backend.d3d12Device || !backend.d3d11Device)
			return;
		auto current = state.load(std::memory_order_acquire);
		const auto programs = ProgramCache().ready.load(std::memory_order_acquire);
		if (!programs || programs->device.get() != backend.d3d12Device.get())
			return;
		if (!current || current->programs != programs || current->backend.commandQueue.get() != backend.commandQueue.get()) {
			current = std::make_shared<State>(backend, programs);
			if (auto old = state.exchange(current, std::memory_order_acq_rel)) {
				old->retired.store(true, std::memory_order_release);
				old->completion.notify_all();
			}
		}
		const uint32_t prepared = programs->prepared.load(std::memory_order_acquire);
		if (!(prepared & RegenerationPack))
			lighting.amdRayRegeneration = false;
		if (!(prepared & AmdCacheApply) && lighting.radianceCache == NativeRays::RadianceCacheMode::AmdFsr) {
			lighting.radianceCache = NativeRays::RadianceCacheMode::Off;
			lighting.cacheOverlay = false;
		}
		// At most one final recording can own history. Rejection never executes
		// the record path on the render thread, including during shutdown.
		if (globals::game::quitGame)
			return;
		{
			std::scoped_lock lock(current->mutex);
			if (current->submittedIdentity == camera->identity) {
				++current->duplicateOffers;
				return;
			}
			if (current->busy.exchange(true, std::memory_order_acq_rel)) {
				++current->busySkipped;
				return;
			}
			current->offered = camera->identity;
			current->offeredRevision = camera->revision;
			current->mailbox.reset();
		}
		auto task = [current, camera = std::move(camera), scene = std::move(scene), characters = std::move(characters),
						format, mode, diffuse = std::move(diffuse), lighting = std::move(lighting)]() mutable {
			current->Run(*camera, std::move(scene), std::move(characters), format, mode, diffuse, lighting);
		};
		const auto scheduler = DX12::GetTaskScheduler();
		if (!scheduler || !scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, std::move(task))) {
			++current->rejected;
			TracyPlot("NativeVisibility.rejected", int64_t(current->rejected.load()));
			current->Complete();
		}
	}

	std::optional<NativeComposite::Output> PrimaryVisibility::Take(const NativeCameraSnapshot& camera, uint32_t mode)
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current)
			return {};
		std::unique_lock lock(current->mutex);
		current->publicationWaitMs.store(0.0, std::memory_order_relaxed);
		if (current->busy.load(std::memory_order_acquire) && current->offered == camera.identity &&
			current->offeredRevision == camera.revision) {
			ZoneScopedN("NativeComposite::AwaitCurrentPublication");
			const auto start = std::chrono::steady_clock::now();
			const bool completed = current->completion.wait_for(lock, std::chrono::milliseconds(250), [&] {
				return !current->busy.load(std::memory_order_acquire) || current->retired.load(std::memory_order_acquire);
			});
			const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
			current->publicationWaitMs.store(us / 1000.0, std::memory_order_relaxed);
			TracyPlot("NativeComposite.PublicationWaitUs", us);
			if (!completed) {
				++current->timeouts;
				return {};
			}
		}
		if (current->retired.load(std::memory_order_acquire) || current->programs != ProgramCache().ready.load(std::memory_order_acquire))
			return {};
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
		return { { "active", true }, { "busy", current->busy.load() }, { "dispatches", current->dispatched.load() }, { "duplicateOffers", current->duplicateOffers.load() },
			{ "staticOffers", current->staticOffers.load() }, { "staticReuses", current->staticReuses.load() }, { "staticSlotMisses", current->staticSkips.load() },
			{ "clears", current->clears.load() }, { "published", current->published.load() }, { "taken", current->consumed.load() },
			{ "stale", current->stale.load() }, { "busySkipped", current->busySkipped.load() }, { "consumerTimeouts", current->timeouts.load() }, { "schedulerRejected", current->rejected.load() },
			{ "unavailableScene", current->unavailable.load() }, { "slotDeferred", current->slotDeferred.load() }, { "failures", current->failures.load() },
			{ "deviceMismatch", current->deviceMismatch.load() }, { "lateDiagnostic", current->lateDiagnostic.load() },
			{ "submittedFrame", current->submittedFrame.load() }, { "submittedScope", current->submittedScope.load() },
			{ "staticInstances", current->staticInstances.load() }, { "staticBlas", current->staticBlas.load() },
			{ "staticBlasBytes", current->staticBytes.load() }, { "staticTlasBytes", current->topBytes.load() },
			{ "staticTriangles", current->staticTriangles.load() }, { "actorTriangles", current->actorTriangles.load() },
			{ "dynamicInstances", current->dynamicInstances.load() }, { "rigidInstances", current->rigidInstances.load() },
			{ "prepared", current->prepared.load() }, { "observed", current->observed.load() }, { "duplicates", current->duplicates.load() },
			{ "timedFrame", current->timedFrame.load() }, { "commandListMs", current->listMs.load() },
			{ "primaryMs", current->rayMs.load() }, { "cacheMs", current->cacheMs.load() },
			{ "reconstructionMs", current->reconstructionMs.load() }, { "compositeMs", current->compositeMs.load() },
			{ "filterActive", current->filterActive.load() }, { "filterRequested", current->filterRequested.load() },
			{ "historyRequired", current->historyRequired.load() }, { "historyLimit", NativeRays::kMaxRadianceHistoryBytes },
			{ "publicationWaitMs", current->publicationWaitMs.load() }, { "queueWaitCount", current->queueWaitCount.load() },
			{ "previousFenceGap", current->previousFenceGap.load() }, { "currentFenceGap", current->currentFenceGap.load() },
			{ "cameraRevision", current->lastRevision.load() }, { "width", current->lastWidth.load() }, { "height", current->lastHeight.load() },
			{ "clusteredLights", current->clusteredLights.load() }, { "clusterOverflow", current->clusterOverflow.load() }, { "overfullCells", current->overfullCells.load() },
			{ "domains", current->lastDomains.load() }, { "frameAllocationBytes", current->lastBytes.load() },
			{ "cacheAllocationBytes", current->cacheAllocationBytes.load() }, { "spatialEntries", current->spatialEntries.load() },
			{ "amdFrozen", current->amdFrozen.load() }, { "cacheSampleMode", current->cacheSampleMode.load() },
			{ "cacheHits", current->cacheCounters[0].load() }, { "cacheMisses", current->cacheCounters[1].load() },
			{ "cacheRefreshes", current->cacheCounters[2].load() }, { "cacheCollisions", current->cacheCounters[3].load() },
			{ "cacheQueries", current->cacheCounters[0].load() }, { "cacheTargets", current->cacheCounters[1].load() },
			{ "availableBudgetBytes", current->budgetAvailable.load() }, { "samplingLayoutActive", current->activeSamplingLayout.load() }, { "amdRayRegenerationMask", current->amdRayRegenerationMask.load() }, { "amdCacheActive", current->amdCacheActive.load() }, { "amdCacheFrames", current->amdCacheFrames.load() }, { "gpuTimingValid", current->timingValid.load() }, { "gpuMs", current->lastGpuMs.load() } };
	}
}

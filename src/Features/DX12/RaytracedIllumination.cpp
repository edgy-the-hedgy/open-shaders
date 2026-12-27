#include "RaytracedIllumination.h"

#include "DX12GpuRetirement.h"
#include "DX12Control.h"
#include "IlluminationCapture.h"
#include "IlluminationGeometry.h"
#include "IlluminationAtlas.h"
#include "IlluminationPipeline.h"
#include "IlluminationMotion.h"
#include "IlluminationRegeneration.h"
#include "IlluminationDenoise.h"
#include "../NativeRays/LightPublication.h"
#include "Utils/TracyZones.h"
#include "NativeResourceUpload.h"
#include "../NativeLLF/NativeLightRenderer.h"
#include "../NativeLLF/NativeLLF.h"
#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "Features/TerrainBlending.h"
#include "Globals.h"
#include "GpuPass.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "NativePipelineCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/LazyShader.h"
#include "VideoMemoryBudget.h"
#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"

#include <array>
#include <directx/d3dx12.h>
#include <stdexcept>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kWaterReflectionSlot = 30;
		constexpr UINT kCommandSlots = 4;
		constexpr UINT kMaxProgramBytes = 4 * VideoMemoryBudget::kMiB;
		constexpr UINT kInputCount = 2, kOutputCount = 3;
		enum RootSlot : UINT
		{
			StaticScene,
			MovingScene,
			Textures,
			Atlas,
			StaticHits,
			MovingHits,
			Materials,
			Lights,
			Camera,
			RootCount
		};

		struct TraceConstants
		{
			Matrix viewProjection, inverseViewProjection;
			float4 adjust, eye;
			DX12Native::CasterBounds::Packed bounds;
			uint32_t width, height, stamp, moving;
			uint32_t flags, staticCount, movingCount, staticTextures;
			float giStrength, reflectionStrength, giDistance, reflectionDistance;
			float maxRoughness;
			uint32_t lightCount, signalMask, checkerMask;
		};
		static_assert(sizeof(TraceConstants) == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
		static_assert(kHitGI == kIlluminationRRGI && kHitReflection == kIlluminationRRSpecular);
		constexpr UINT kGeometryStart = kInputCount + kOutputCount + 1;

		struct Targets
		{
			UINT width, height;
			std::unique_ptr<WrappedResource> receivers, cache, diffuse, specular;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			IlluminationRegeneration regeneration;
			IlluminationDenoise denoise;
			IlluminationOutputs outputs;
			winrt::com_ptr<ID3D12Resource> distances;
			DX12::IlluminationSettings lastSettings;
			uint32_t scope = 0;
			bool requestedGuides = false;

			Targets(const GraphicsBackend& backend, UINT w, UINT h, bool guides) :
				width(w), height(h), requestedGuides(guides)
			{
				auto* device = backend.d3d12Device.get();
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = (w + kIlluminationScale - 1) / kIlluminationScale;
				desc.Height = (h + kIlluminationScale - 1) / kIlluminationScale;
				desc.MipLevels = desc.SampleDesc.Count = 1;
				desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				if (guides) {
					D3D12_FEATURE_DATA_FORMAT_SUPPORT format{ desc.Format };
					DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format)));
					if (!(format.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
						throw std::runtime_error("RGBA16F UAV loads are unavailable");
				}
				const UINT layers = guides ? kIlluminationRRInputLayers : kIlluminationInputLayers;
				const uint64_t pixelBytes = 8 * (layers + kOutputCount - (guides ? 0u : 1u));
				constexpr uint64_t kCacheBytes = sizeof(uint32_t) * kIlluminationCacheLayers * kIlluminationCacheSide * (kIlluminationCacheSide + 1);
				if (pixelBytes * desc.Width * desc.Height + kCacheBytes > VideoMemoryBudget{}.Query(device, 0).effectiveBytes)
					throw std::runtime_error("insufficient local memory for illumination surfaces");
				const auto wrap = [&](UINT count, const char* name) {
					desc.ArraySize = count;
					return std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, name);
				};
				receivers = wrap(layers, "RaytracedIllumination::Receivers");
				diffuse = wrap(1, "RaytracedIllumination::Diffuse");
				specular = wrap(1, "RaytracedIllumination::Specular");
				if (guides) {
					const auto distanceDesc = CD3DX12_RESOURCE_DESC::Tex2D(desc.Format, desc.Width, desc.Height, 1, 1, 1, 0,
						D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					distances = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, distanceDesc,
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::HitDistances");
				}
				desc.Width = kIlluminationCacheSide;
				desc.Height = kIlluminationCacheSide + 1;
				desc.Format = DXGI_FORMAT_R32_UINT;
				cache = wrap(kIlluminationCacheLayers, "RaytracedIllumination::RadianceCache");

				const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kInputCount + kOutputCount, D3D12_DESCRIPTOR_HEAP_FLAG_NONE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.put())));
				heap->SetName(L"RaytracedIllumination::Descriptors");
				auto handle = heap->GetCPUDescriptorHandleForHeapStart();
				const auto step = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
				for (auto* input : { receivers.get(), cache.get() }) {
					device->CreateShaderResourceView(input->resource.get(), nullptr, handle);
					handle.ptr += step;
				}
				for (auto* output : { diffuse.get(), specular.get() }) {
					device->CreateUnorderedAccessView(output->resource.get(), nullptr, nullptr, handle);
					handle.ptr += step;
				}
				D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
				view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				device->CreateUnorderedAccessView(distances.get(), nullptr, &view, handle);
			}

			UINT Groups(UINT axis) const
			{
				constexpr UINT extent = kIlluminationScale * kIlluminationGroup;
				return (axis + extent - 1) / extent;
			}
		};

		struct Submission
		{
			std::shared_ptr<const TopLevel> scene;
			std::shared_ptr<const CharacterCasterFrame> moving;
			std::shared_ptr<Targets> targets;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> list;
			HitUpload upload;
			std::shared_ptr<void> regeneration, filter;
			std::shared_ptr<void> vegetation;
			D3D12_GPU_VIRTUAL_ADDRESS secondaryScene = 0;
			uint64_t completion = 0;
		};

		void WaitForProducer(ID3D12CommandQueue* queue, ID3D12Fence* fence, uint64_t value)
		{
			if (!fence || !value || value == UINT64_MAX)
				throw std::runtime_error("unpublished acceleration structure");
			const auto done = fence->GetCompletedValue();
			if (done == UINT64_MAX)
				throw std::runtime_error("acceleration device removed");
			if (done < value)
				DX::ThrowIfFailed(queue->Wait(fence, value));
		}
	}

	struct IlluminationPass::Resources
	{
		GraphicsBackend backend;
		Util::LazyShader<ID3D11ComputeShader> prepare;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		SharedFence captured, traced;
		IlluminationAtlas atlas;
		IlluminationPipeline rayPipeline;
		IlluminationMotion motion;
		std::array<Submission, kCommandSlots> submissions{};
		std::shared_ptr<Targets> current;
		uint64_t lastSubmission = 0;

		explicit Resources(const GraphicsBackend& requested) :
			backend(requested)
		{
			auto* device = backend.d3d12Device.get();
			auto* raster = backend.d3d11Device.get();
			std::vector<std::pair<const char*, const char*>> defines;
			if (globals::features::terrainBlending.loaded)
				defines.emplace_back("TERRAIN_BLENDING", nullptr);
			if (!prepare.Get(L"Data\\Shaders\\DX12NativeScene\\PrepareIllumination.hlsl", defines, "cs_5_0", "main", "RaytracedIllumination::Prepare"))
				throw std::runtime_error("receiver shader unavailable");

			CD3DX12_DESCRIPTOR_RANGE ranges[4]{};
			ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kInputCount, 2);
			ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kOutputCount, 0);
			ranges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 9);
			ranges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kHitGeometrySlots, 0, 1);
			CD3DX12_ROOT_PARAMETER params[RootCount]{};
			params[StaticScene].InitAsShaderResourceView(0);
			params[MovingScene].InitAsShaderResourceView(1);
			params[Textures].InitAsDescriptorTable(UINT(std::size(ranges)), ranges);
			for (UINT index = Atlas; index <= Lights; ++index)
				params[index].InitAsShaderResourceView(4 + index - Atlas);
			params[Camera].InitAsConstantBufferView(0);
			const CD3DX12_ROOT_SIGNATURE_DESC signature(RootCount, params);
			winrt::com_ptr<ID3DBlob> serialized, errors;
			DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
			const auto* data = serialized->GetBufferPointer();
			const auto bytes = serialized->GetBufferSize();
			DX::ThrowIfFailed(device->CreateRootSignature(0, data, bytes, IID_PPV_ARGS(root.put())));
			root->SetName(L"RaytracedIllumination::Root");
			pipeline = LoadNativeCompute(device, root.get(), PipelineFingerprint(data, bytes), "RaytracedIllumination.dxil", kMaxProgramBytes);
			pipeline->SetName(L"RaytracedIllumination::Trace");
			captured.Create(device, raster, "RaytracedIllumination::Captured");
			traced.Create(device, raster, "RaytracedIllumination::Traced");
		}

		Submission* Begin(UINT width, UINT height, bool guides)
		{
			const auto completed = traced.fence12->GetCompletedValue();
			if (completed == UINT64_MAX)
				throw std::runtime_error("illumination device removed");
			Submission* available = nullptr;
			for (auto& slot : submissions) {
				if (slot.completion > completed)
					continue;
				slot.scene.reset();
				slot.vegetation.reset();
				slot.moving.reset();
				slot.regeneration.reset();
				slot.filter.reset();
				slot.targets.reset();
				slot.upload.clusters.reset();
				if (!available)
					available = &slot;
			}
			if (!available)
				return nullptr;
			if (!current || current->width != width || current->height != height || current->requestedGuides != guides) {
				try {
					current = std::make_shared<Targets>(backend, width, height, guides);
				} catch (const std::exception& error) {
					if (!guides)
						throw;
					logger::warn("[Raytraced Illumination] Reconstruction guides unavailable: {}. Using spatial resolve.", error.what());
					if (!current || current->width != width || current->height != height)
						current = std::make_shared<Targets>(backend, width, height, false);
					current->requestedGuides = true;
				}
			}
			auto& slot = *available;
			slot.targets = current;
			if (slot.list) {
				DX::ThrowIfFailed(slot.allocator->Reset());
				DX::ThrowIfFailed(slot.list->Reset(slot.allocator.get(), pipeline.get()));
			} else {
				const auto type = backend.commandQueue->GetDesc().Type;
				auto* device = backend.d3d12Device.get();
				DX::ThrowIfFailed(device->CreateCommandAllocator(type, IID_PPV_ARGS(slot.allocator.put())));
				slot.allocator->SetName(L"RaytracedIllumination::Allocator");
				DX::ThrowIfFailed(device->CreateCommandList(0, type, slot.allocator.get(), pipeline.get(), IID_PPV_ARGS(slot.list.put())));
				slot.list->SetName(L"RaytracedIllumination::Commands");
			}
			return available;
		}

		void Capture(const IlluminationInputs& inputs, uint32_t scope)
		{
			CS_GPU_PASS("RaytracedIllumination::Prepare");
			auto* context = backend.d3d11Context.get();
			if (current->scope != scope || globals::state->ShouldResetHistory()) {
				const UINT zero[4]{};
				context->ClearUnorderedAccessViewUint(current->cache->uav, zero);
				current->scope = scope;
			}
			ID3D11ShaderResourceView* sources[]{ inputs.main, inputs.normalGloss, inputs.reflectance, inputs.depth, inputs.shadowVisibility, inputs.albedo, inputs.motion };
			ID3D11UnorderedAccessView* outputs[]{ current->receivers->uav, current->cache->uav };
			globals::state->BindSharedDataCS(context);
			context->CSSetShaderResources(0, UINT(std::size(sources)), sources);
			context->CSSetUnorderedAccessViews(0, UINT(std::size(outputs)), outputs, nullptr);
			context->CSSetShader(prepare.get(), nullptr, 0);
			context->Dispatch(current->Groups(current->width), current->Groups(current->height), 1);
			std::ranges::fill(sources, nullptr);
			std::ranges::fill(outputs, nullptr);
			context->CSSetShaderResources(0, UINT(std::size(sources)), sources);
			context->CSSetUnorderedAccessViews(0, UINT(std::size(outputs)), outputs, nullptr);
			context->CSSetShader(nullptr, nullptr, 0);
			DX::ThrowIfFailed(context->Signal(captured.fence11.get(), captured.Next()));
			context->Flush();
		}

		void BindLights(Submission& slot, TraceConstants& constants, D3D12_CPU_DESCRIPTOR_HANDLE handle, bool shade)
		{
			auto* device = backend.d3d12Device.get();
			const auto inventory = shade ? NativeLLF::Get().Get(globals::game::graphicsState->GetFrameCount()) : nullptr;
			std::vector<HitLight> lights;
			ClusterResource cluster;
			if (inventory && inventory->scope == slot.scene->scope && !inventory->sources.empty()) {
				cluster = NativeLLF::GetRenderer().GetCompletedClusterResource(*inventory);
				if (!cluster.owner || !cluster.resource || !cluster.size[0] ||
					!(cluster.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))
					cluster = {};
				if (cluster.resource)
					constants.flags |= kHitClusters;
				const auto count = std::min<size_t>(inventory->sources.size(), cluster.resource ? kClusterLightLimit : kClusterDirectIndices);
				lights.reserve(count);
				for (size_t i = 0; i < count; ++i) {
					const auto& source = inventory->sources[i];
					const auto light = NativeRays::PackLight(source);
					if (!light || (source.spot && !source.projectionValid)) {
						lights.emplace_back();
						continue;
					}
					lights.push_back({ std::bit_cast<float4>(light->positionRadius), std::bit_cast<float4>(light->colorFade),
						std::bit_cast<float4>(light->cone), std::bit_cast<float4>(light->attenuation) });
				}
			}
			constants.lightCount = uint32_t(lights.size());
			const auto bytes = lights.size() * sizeof(HitLight);
			auto* data = HitUpload::Reserve(slot.upload.lights, device, bytes, L"RaytracedIllumination::Lights");
			if (bytes)
				Util::WriteNativeUpload(data, lights.data(), bytes);

			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_UINT;
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(cluster.resource, &view, handle);
			slot.upload.clusters = std::move(cluster.owner);
		}

		void BindHitData(Submission& slot, TraceConstants& constants, const DX12::IlluminationSettings& settings, const DX12::IlluminationPlan& plan)
		{
			ZoneScopedN("DX12::Illumination::HitData");
			auto* device = backend.d3d12Device.get();
			auto* list = slot.list.get();
			auto& upload = slot.upload;
			const bool reflection = (plan.active & kHitReflection) != 0;
			const bool shade = (settings.TraceGI() && settings.offscreenGI) || (reflection && settings.offscreenReflections);
			const bool hitData = shade || (plan.active && slot.scene->inputs->illuminationCutouts);
			constants.flags = plan.active | settings.OcclusionFlags() | (reflection && settings.waterReflections ? kHitWater : 0) |
			                  (settings.offscreenGI ? kHitOffscreenGI : 0) |
			                  (settings.offscreenReflections ? kHitOffscreenReflection : 0) |
			                  (settings.secondaryShadows ? kHitShadows : 0) |
			                  (slot.targets->distances ? kHitRecordDistances : 0);
			constants.checkerMask = plan.checker;
			constants.giStrength = settings.TraceGI() ? settings.giStrength : 0.f;
			constants.reflectionStrength = settings.reflectionStrength;
			constants.giDistance = settings.TraceGI() ? settings.giDistance : settings.aoRadius;
			constants.reflectionDistance = settings.reflectionDistance;
			constants.maxRoughness = settings.maxRoughness;
			const auto geometry = hitData ? slot.scene->illumination : nullptr;
			const auto* moving = shade ? slot.moving.get() : nullptr;

			constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			if (!upload.heap) {
				const D3D12_DESCRIPTOR_HEAP_DESC desc{ type, kGeometryStart + kHitGeometrySlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(upload.heap.put())));
				upload.heap->SetName(L"RaytracedIllumination::SubmissionDescriptors");
			}
			const auto step = device->GetDescriptorHandleIncrementSize(type);
			const auto begin = upload.heap->GetCPUDescriptorHandleForHeapStart();
			device->CopyDescriptorsSimple(kInputCount + kOutputCount, begin, slot.targets->heap->GetCPUDescriptorHandleForHeapStart(), type);
			BindLights(slot, constants, CD3DX12_CPU_DESCRIPTOR_HANDLE(begin, kGeometryStart - 1, step), shade);

			uint32_t next = 0;
			const auto bindRaw = [&](ID3D12Resource* resource) {
				D3D12_SHADER_RESOURCE_VIEW_DESC view{};
				view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				view.Format = DXGI_FORMAT_R32_TYPELESS;
				view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
				view.Buffer.NumElements = UINT(resource->GetDesc().Width / sizeof(uint32_t));
				device->CreateShaderResourceView(resource, &view, CD3DX12_CPU_DESCRIPTOR_HANDLE(begin, kGeometryStart + next++, step));
			};
			if (geometry) {
				constants.staticCount = uint32_t(slot.scene->inputs->geometry.size());
				constants.staticTextures = uint32_t(geometry->paths.size());
				for (const auto& page : geometry->pages)
					bindRaw(page.get());
			}
			HitDirectory directory;
			size_t uvBytes = 0;
			if (moving) {
				constants.movingCount = uint32_t(moving->surfaces.size());
				for (const auto& surface : moving->surfaces) {
					const auto* capture = surface.illumination.get();
					uint32_t index = kHitNoResource, offset = kHitNoResource;
					if (surface.renderPositions && surface.renderIndices && next + 2 <= kHitGeometrySlots) {
						index = next;
						bindRaw(surface.renderPositions.get());
						bindRaw(surface.renderIndices.get());
						if (capture && capture->packedUVs.size() == surface.vertexCount && reflection && settings.offscreenReflections) {
							offset = uint32_t(uvBytes);
							uvBytes += capture->packedUVs.size() * sizeof(uint32_t);
						}
					}
					directory.Append(capture, index, offset);
				}
			}
			auto* dynamic = HitUpload::Reserve(upload.moving, device, directory.Bytes() + uvBytes, L"RaytracedIllumination::MovingInstances");
			if (uvBytes) {
				Util::NativeUploadMapping mapping(dynamic);
				for (size_t i = 0; i < directory.instances.size(); ++i) {
					auto& offset = directory.instances[i].offset;
					if (offset == kHitNoResource)
						continue;
					offset += uint32_t(directory.Bytes());
					const auto& packed = moving->surfaces[i].illumination->packedUVs;
					mapping.Write(offset, packed.data(), packed.size() * sizeof(uint32_t));
				}
			}
			if (directory.Bytes())
				directory.Upload(dynamic);

			auto* tiles = hitData ? atlas.Update(device, list, upload, slot.scene->scope, geometry, directory.paths) : dynamic;
			ID3D12DescriptorHeap* heaps[]{ upload.heap.get() };
			list->SetDescriptorHeaps(1, heaps);
			list->SetComputeRootDescriptorTable(Textures, upload.heap->GetGPUDescriptorHandleForHeapStart());
			list->SetComputeRootShaderResourceView(Atlas, tiles->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(StaticHits, geometry ? geometry->directory->GetGPUVirtualAddress() : dynamic->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(MovingHits, dynamic->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(Materials, hitData ? upload.materials->GetGPUVirtualAddress() : dynamic->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(Lights, upload.lights->GetGPUVirtualAddress());
		}

		void Record(Submission& slot, const DX12::IlluminationSettings& settings, const DX12::IlluminationPlan& plan)
		{
			auto* list = slot.list.get();
			auto& targets = *slot.targets;
			const auto& frame = globals::game::frameBufferCached.nonVR;
			const auto& view = frame.CameraViewInverse;
			TraceConstants constants{
				frame.CameraViewProj, frame.CameraViewProjInverse, frame.CameraPosAdjust,
				{ view.m[0][3], view.m[1][3], view.m[2][3], 1.0f },
				slot.moving ? slot.moving->bounds.Pack() : CasterBounds::Packed{},
				targets.width, targets.height, globals::state->frameCount + 1u, slot.moving ? 1u : 0u
			};
			const auto scene = slot.secondaryScene;
			list->SetComputeRootSignature(root.get());
			list->SetComputeRootShaderResourceView(StaticScene, scene);
			list->SetComputeRootShaderResourceView(MovingScene, slot.moving ? slot.moving->acceleration->GetGPUVirtualAddress() : scene);
			BindHitData(slot, constants, settings, plan);
			const bool split = plan.InlineOutputs() && plan.PipelineOutputs();
			std::array passes{ constants, constants };
			passes[0].signalMask = plan.InlineOutputs() ? plan.InlineOutputs() : plan.PipelineOutputs();
			passes[1].signalMask = plan.PipelineOutputs();
			if (targets.distances)
				passes[1].flags |= kHitSecondPass;
			const auto bytes = split ? sizeof(passes) : sizeof(TraceConstants);
			auto* camera = HitUpload::Reserve(slot.upload.camera, backend.d3d12Device.get(), bytes, L"RaytracedIllumination::Camera");
			Util::WriteNativeUpload(camera, passes.data(), bytes);
			const auto transition = [](const auto& texture, D3D12_RESOURCE_STATES state) {
				return CD3DX12_RESOURCE_BARRIER::Transition(texture->resource.get(), D3D12_RESOURCE_STATE_COMMON, state);
			};
			D3D12_RESOURCE_BARRIER barriers[]{
				transition(targets.receivers, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				transition(targets.cache, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				transition(targets.diffuse, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				transition(targets.specular, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			};
			list->ResourceBarrier(UINT(std::size(barriers)), barriers);
			auto* device = backend.d3d12Device.get();
			for (unsigned i = 0; i < (split ? 2u : 1u); ++i) {
				if (i && targets.distances) {
					const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(targets.distances.get());
					list->ResourceBarrier(1, &barrier);
				}
				list->SetComputeRootConstantBufferView(Camera, camera->GetGPUVirtualAddress() + i * sizeof(TraceConstants));
				if (passes[i].signalMask == plan.PipelineOutputs()) {
					const auto extent = targets.receivers->resource->GetDesc();
					if (rayPipeline.Dispatch(device, root.get(), list, UINT(extent.Width), extent.Height))
						continue;
					list->SetPipelineState(pipeline.get());
				}
				list->Dispatch(targets.Groups(targets.width), targets.Groups(targets.height), 1);
			}
			targets.outputs = { targets.diffuse->srv, targets.specular->srv, targets.receivers->srv };
			if (targets.distances) {
				const bool reset = globals::state->ShouldResetHistory() || targets.lastSettings != settings;
				IlluminationFilterInputs inputs{
					targets.receivers->resource.get(), targets.diffuse->resource.get(), targets.specular->resource.get(),
					targets.distances.get(), constants.stamp, targets.scope,
					plan.regeneration, plan.checker, reset, settings.waterReflections };
				const auto regenerated = targets.regeneration.Record(device, list, inputs, slot.regeneration);
				inputs.signals = plan.DenoiseOutputs(regenerated, settings.TraceAO());
				targets.denoise.Record(backend, list, inputs, regenerated, targets.outputs, slot.filter);
				targets.lastSettings = settings;
				TracyPlot("DX12.Illumination.Regenerated", int64_t(regenerated));
			}
			for (auto& barrier : barriers)
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			list->ResourceBarrier(UINT(std::size(barriers)), barriers);
			DX::ThrowIfFailed(list->Close());
		}

		void Execute(Submission& slot)
		{
			auto* queue = backend.commandQueue.get();
			WaitForProducer(queue, slot.scene->producerFence.get(), slot.scene->producerValue);
			if (slot.moving)
				WaitForProducer(queue, slot.moving->readyFence.get(), slot.moving->readyValue);
			WaitForProducer(queue, captured.fence12.get(), captured.value);
			ID3D12CommandList* lists[]{ slot.list.get() };
			queue->ExecuteCommandLists(1, lists);
			lastSubmission = kUntrackedFenceValue;
			DX::ThrowIfFailed(queue->Signal(traced.fence12.get(), traced.Next()));
			lastSubmission = slot.completion = traced.value;
		}
	};

	void IlluminationOutputs::BindWater() const
	{
		ID3D11ShaderResourceView* surfaces[]{ specular, receivers };
		globals::d3d::context->PSSetShaderResources(kWaterReflectionSlot, UINT(std::size(surfaces)), surfaces);
	}

	IlluminationPass::~IlluminationPass()
	{
		Reset();
	}

	void IlluminationPass::Reset()
	{
		failed = false;
		if (auto held = std::move(resources)) {
			auto device = held->backend.d3d12Device;
			auto dependency = FencePoint(held->traced.fence12.get(), held->lastSubmission);
			RetireAfterFences(std::move(held), std::move(device), { std::move(dependency) });
		}
	}

	bool IlluminationPass::Submit(const GraphicsBackend& backend, const IlluminationInputs& inputs,
		std::shared_ptr<const TopLevel> scene, std::shared_ptr<const CharacterCasterFrame> moving)
	{
		if (failed || !inputs.main || !inputs.normalGloss || !inputs.reflectance || !inputs.depth)
			return false;
		const auto viewport = Util::ConvertToDynamic(globals::state->screenSize);
		const auto valid = [](float axis) {
			return std::isfinite(axis) && axis >= 1.0f && axis <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
		};
		if (!valid(viewport.x) || !valid(viewport.y))
			return false;
		CS_GPU_PASS("RaytracedIllumination::Trace");
		try {
			if (!resources)
				resources = std::make_shared<Resources>(backend);
			const auto settings = globals::features::dx12Control.GetIlluminationSettings();
			const DX12::IlluminationPlan plan(settings);
			const bool guides = (plan.regeneration || plan.denoise) && inputs.albedo && inputs.motion;
			auto* slot = resources->Begin(UINT(viewport.x), UINT(viewport.y), guides);
			if (!slot)
				return false;
			slot->scene = std::move(scene);
			slot->secondaryScene = slot->scene->acceleration->GetGPUVirtualAddress();
			if (plan.active) {
				slot->moving = std::move(moving);
				slot->secondaryScene = resources->motion.Record(backend, slot->scene, slot->list.get(), slot->vegetation);
			}
			resources->Capture(inputs, slot->scene->scope);
			resources->Record(*slot, settings, plan);
			resources->Execute(*slot);
			return true;
		} catch (const std::exception& error) {
			logger::error("[Raytraced Illumination] {}. Retaining raster lighting until reset.", error.what());
			failed = true;
			return false;
		}
	}

	IlluminationOutputs IlluminationPass::Acquire()
	{
		if (!resources || failed || !resources->lastSubmission)
			return {};
		const auto& gpu = *resources;
		const auto done = gpu.traced.fence11->GetCompletedValue();
		if (done == UINT64_MAX || (done < gpu.lastSubmission &&
			FAILED(gpu.backend.d3d11Context->Wait(gpu.traced.fence11.get(), gpu.lastSubmission)))) {
			logger::error("[Raytraced Illumination] GPU handoff failed. Retaining raster lighting until reset.");
			failed = true;
			return {};
		}
		return gpu.current->outputs;
	}
}

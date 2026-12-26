#include "RaytracedIllumination.h"

#include "DX12GpuRetirement.h"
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
			Camera,
			RootCount
		};

		struct TraceConstants
		{
			Matrix viewProjection, inverseViewProjection;
			float4 adjust, eye;
			DX12Native::CasterBounds::Packed bounds;
			uint32_t width, height, stamp, moving;
		};
		static_assert(sizeof(TraceConstants) == 52 * sizeof(uint32_t));
		constexpr UINT kRootWords = sizeof(TraceConstants) / sizeof(uint32_t);

		struct Targets
		{
			UINT width, height;
			std::unique_ptr<WrappedResource> receivers, cache, diffuse, specular, water;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			uint32_t scope = 0;

			Targets(const GraphicsBackend& backend, UINT w, UINT h) :
				width(w), height(h)
			{
				auto* device = backend.d3d12Device.get();
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = (w + kIlluminationScale - 1) / kIlluminationScale;
				desc.Height = (h + kIlluminationScale - 1) / kIlluminationScale;
				desc.MipLevels = desc.SampleDesc.Count = 1;
				desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				constexpr uint64_t kPixelBytes = 8 * (kIlluminationInputLayers + kOutputCount);
				constexpr uint64_t kCacheBytes = sizeof(uint32_t) * kIlluminationCacheLayers * kIlluminationCacheSide * kIlluminationCacheSide;
				if (kPixelBytes * desc.Width * desc.Height + kCacheBytes > VideoMemoryBudget{}.Query(device, 0).effectiveBytes)
					throw std::runtime_error("insufficient local memory for illumination surfaces");
				const auto wrap = [&](UINT layers, const char* name) {
					desc.ArraySize = layers;
					return std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, name);
				};
				receivers = wrap(kIlluminationInputLayers, "RaytracedIllumination::Receivers");
				diffuse = wrap(1, "RaytracedIllumination::Diffuse");
				specular = wrap(1, "RaytracedIllumination::Specular");
				water = wrap(1, "RaytracedIllumination::Water");
				desc.Width = desc.Height = kIlluminationCacheSide;
				desc.Format = DXGI_FORMAT_R32_UINT;
				cache = wrap(kIlluminationCacheLayers, "RaytracedIllumination::RadianceCache");

				const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kInputCount + kOutputCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.put())));
				heap->SetName(L"RaytracedIllumination::Descriptors");
				auto handle = heap->GetCPUDescriptorHandleForHeapStart();
				const auto step = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
				for (auto* input : { receivers.get(), cache.get() }) {
					device->CreateShaderResourceView(input->resource.get(), nullptr, handle);
					handle.ptr += step;
				}
				for (auto* output : { diffuse.get(), specular.get(), water.get() }) {
					device->CreateUnorderedAccessView(output->resource.get(), nullptr, nullptr, handle);
					handle.ptr += step;
				}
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

			CD3DX12_DESCRIPTOR_RANGE ranges[2]{};
			ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kInputCount, 2);
			ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kOutputCount, 0);
			CD3DX12_ROOT_PARAMETER params[RootCount]{};
			params[StaticScene].InitAsShaderResourceView(0);
			params[MovingScene].InitAsShaderResourceView(1);
			params[Textures].InitAsDescriptorTable(UINT(std::size(ranges)), ranges);
			params[Camera].InitAsConstants(kRootWords, 0);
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

		Submission* Begin(UINT width, UINT height)
		{
			const auto completed = traced.fence12->GetCompletedValue();
			if (completed == UINT64_MAX)
				throw std::runtime_error("illumination device removed");
			Submission* available = nullptr;
			for (auto& slot : submissions) {
				if (slot.completion > completed)
					continue;
				slot.scene.reset();
				slot.moving.reset();
				slot.targets.reset();
				if (!available)
					available = &slot;
			}
			if (!available)
				return nullptr;
			if (!current || current->width != width || current->height != height)
				current = std::make_shared<Targets>(backend, width, height);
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
			ID3D11ShaderResourceView* sources[]{ inputs.main, inputs.normalGloss, inputs.reflectance, inputs.depth, inputs.shadowVisibility };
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

		void Record(Submission& slot)
		{
			auto* list = slot.list.get();
			auto& targets = *slot.targets;
			const auto& frame = globals::game::frameBufferCached.nonVR;
			const auto& view = frame.CameraViewInverse;
			const TraceConstants constants{
				frame.CameraViewProj, frame.CameraViewProjInverse, frame.CameraPosAdjust,
				{ view.m[0][3], view.m[1][3], view.m[2][3], 1.0f },
				slot.moving ? slot.moving->bounds.Pack() : CasterBounds::Packed{},
				targets.width, targets.height, globals::state->frameCount + 1u, slot.moving ? 1u : 0u
			};
			const auto scene = slot.scene->acceleration->GetGPUVirtualAddress();
			ID3D12DescriptorHeap* heaps[]{ targets.heap.get() };
			list->SetDescriptorHeaps(1, heaps);
			list->SetComputeRootSignature(root.get());
			list->SetComputeRootShaderResourceView(StaticScene, scene);
			list->SetComputeRootShaderResourceView(MovingScene, slot.moving ? slot.moving->acceleration->GetGPUVirtualAddress() : scene);
			list->SetComputeRootDescriptorTable(Textures, targets.heap->GetGPUDescriptorHandleForHeapStart());
			list->SetComputeRoot32BitConstants(Camera, kRootWords, &constants, 0);
			const auto transition = [](const auto& texture, D3D12_RESOURCE_STATES state) {
				return CD3DX12_RESOURCE_BARRIER::Transition(texture->resource.get(), D3D12_RESOURCE_STATE_COMMON, state);
			};
			D3D12_RESOURCE_BARRIER barriers[]{
				transition(targets.receivers, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				transition(targets.cache, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				transition(targets.diffuse, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				transition(targets.specular, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				transition(targets.water, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			};
			list->ResourceBarrier(UINT(std::size(barriers)), barriers);
			list->Dispatch(targets.Groups(targets.width), targets.Groups(targets.height), 1);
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
		globals::d3d::context->PSSetShaderResources(kWaterReflectionSlot, 1, &water);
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
			auto* slot = resources->Begin(UINT(viewport.x), UINT(viewport.y));
			if (!slot)
				return false;
			slot->scene = std::move(scene);
			slot->moving = std::move(moving);
			resources->Capture(inputs, slot->scene->scope);
			resources->Record(*slot);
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
		const auto& t = *gpu.current;
		return { t.diffuse->srv, t.specular->srv, t.receivers->srv, t.water->srv };
	}
}

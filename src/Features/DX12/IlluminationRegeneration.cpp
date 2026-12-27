#include "IlluminationRegeneration.h"

#include "../NativeRays/AmdRayRegeneration.h"
#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "Globals.h"
#include "GpuPass.h"
#include "NativePipelineCache.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <optional>
#include <stdexcept>

namespace DX12Native
{
	namespace
	{
		using Denoiser = NativeRays::AmdRayRegeneration;
		constexpr uint32_t kIndirectDiffuse = 2, kIndirectSpecular = 3;
		constexpr uint32_t kAll = kIlluminationRRGI | kIlluminationRRSpecular;
		constexpr std::array<uint32_t, 9> kResources{
			Denoiser::Depth, Denoiser::Motion, Denoiser::Normals, Denoiser::Specular, Denoiser::Diffuse,
			Denoiser::Input + kIndirectDiffuse, Denoiser::Input + kIndirectSpecular,
			Denoiser::Output + kIndirectDiffuse, Denoiser::Output + kIndirectSpecular
		};
		constexpr UINT kUavCount = 3 + UINT(kResources.size());
		constexpr size_t kMaxProgramBytes = 4 * VideoMemoryBudget::kMiB;

		struct Constants
		{
			uint32_t width, height, signals, checker, frame, resolve;
		};
		constexpr UINT kWords = sizeof(Constants) / sizeof(uint32_t);

		constexpr uint32_t ToSdkSignals(uint32_t signals)
		{
			return ((signals & kIlluminationRRGI) ? 1u << kIndirectDiffuse : 0u) |
			       ((signals & kIlluminationRRSpecular) ? 1u << kIndirectSpecular : 0u);
		}

		const char* SignalName(uint32_t signals)
		{
			switch (signals) {
			case kIlluminationRRGI:
				return "GI";
			case kIlluminationRRSpecular:
				return "reflections";
			case kAll:
				return "GI and reflections";
			default:
				return "illumination";
			}
		}

		struct Context
		{
			Denoiser rr;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			uint32_t mask = 0;

			void Prepare(ID3D12Device* device, const IlluminationFilterInputs& inputs, uint32_t signals, uint32_t width, uint32_t height)
			{
				if (!rr.Load()) {
					logger::warn("[Raytraced Illumination] FSR RR {} provider unavailable (Win32 {}). Keeping raw samples.", SignalName(signals), rr.loadError);
					return;
				}
				auto& layout = rr.groups.front();
				layout.signals = ToSdkSignals(signals);
				layout.checker = ToSdkSignals(inputs.checker & signals);
				layout.width = width + (layout.checker ? width & 1u : 0u);
				layout.height = height;
				const auto allowance = VideoMemoryBudget{}.Query(device, 0).effectiveBytes;
				if (!rr.AllocateGroup(device, 0, allowance)) {
					if (layout.status == FFX_API_RETURN_OK)
						logger::warn("[Raytraced Illumination] Insufficient memory for FSR RR {} ({} MiB available). Keeping raw samples.",
							SignalName(signals), allowance / VideoMemoryBudget::kMiB);
					else
						logger::warn("[Raytraced Illumination] FSR RR {} creation failed (FFX {}). Keeping raw samples.", SignalName(signals), layout.status);
					return;
				}

				constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
				const D3D12_DESCRIPTOR_HEAP_DESC desc{ type, 1 + kUavCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.put())));
				heap->SetName(L"RaytracedIllumination::RegenerationDescriptors");
				auto dst = heap->GetCPUDescriptorHandleForHeapStart();
				const auto step = device->GetDescriptorHandleIncrementSize(type);
				device->CreateShaderResourceView(inputs.receivers, nullptr, dst);
				const auto append = [&](ID3D12Resource* resource, DXGI_FORMAT format) {
					D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
					view.Format = format;
					view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
					dst.ptr += step;
					device->CreateUnorderedAccessView(resource, nullptr, &view, dst);
				};
				for (auto* output : { inputs.diffuse, inputs.specular, inputs.distances })
					append(output, output->GetDesc().Format);
				for (const auto index : kResources)
					append(rr.textures[index].get(), Denoiser::Format(index));
				mask = signals;
				logger::info("[Raytraced Illumination] FSR RR {} at {}x{}, checker mask {}, estimated {} MiB.",
					SignalName(signals), width, height, signals & inputs.checker, rr.bytes / VideoMemoryBudget::kMiB);
			}
		};
	}

	void IlluminationFilter::Load(ID3D12Device* device, UINT srvs, UINT uavs, UINT words, const char* program, const wchar_t* name)
	{
		CD3DX12_DESCRIPTOR_RANGE ranges[2]{};
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, srvs, 0);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, uavs, 0);
		CD3DX12_ROOT_PARAMETER params[2]{};
		params[0].InitAsDescriptorTable(UINT(std::size(ranges)), ranges);
		params[1].InitAsConstants(words, 0);
		const CD3DX12_ROOT_SIGNATURE_DESC signature(UINT(std::size(params)), params);
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		const auto* data = serialized->GetBufferPointer();
		const auto bytes = serialized->GetBufferSize();
		DX::ThrowIfFailed(device->CreateRootSignature(0, data, bytes, IID_PPV_ARGS(root.put())));
		root->SetName(name);
		pipeline = LoadNativeCompute(device, root.get(), PipelineFingerprint(data, bytes), program, kMaxProgramBytes);
		pipeline->SetName(name);
	}

	struct IlluminationRegeneration::State : IlluminationFilter
	{
		std::array<std::optional<Context>, 2> contexts;
		bool separateGuides = false;
		uint32_t signals = 0, checker = 0, width = 0, height = 0, lastFrame = 0, lastScope = 0;

		void Initialize(ID3D12Device* device, const IlluminationFilterInputs& inputs)
		{
			const auto desc = inputs.diffuse->GetDesc();
			width = UINT(desc.Width);
			height = desc.Height;
			if (!width || !height || inputs.receivers->GetDesc().DepthOrArraySize < kIlluminationRRInputLayers)
				throw std::runtime_error("missing raster guides");
			for (auto* surface : { inputs.receivers, inputs.specular, inputs.distances }) {
				const auto d = surface->GetDesc();
				if (d.Width != width || d.Height != height || d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
					throw std::runtime_error("incompatible regeneration surfaces");
			}
			Load(device, 1, kUavCount, kWords, "IlluminationRegeneration.dxil", L"RaytracedIllumination::Regeneration");

			const auto prepare = [&](std::optional<Context>& context, uint32_t requested) {
				if (!requested)
					return;
				try {
					context.emplace().Prepare(device, inputs, requested, width, height);
					if (context->mask)
						return;
				} catch (const std::exception& e) {
					logger::warn("[Raytraced Illumination] FSR RR {} setup failed: {}. Keeping raw samples.", SignalName(requested), e.what());
				}
				context.reset();
			};
			// GI sees the opaque surface below water. Never feed it the reflection plane's guides.
			prepare(contexts[0], separateGuides ? kIlluminationRRGI : signals);
			if (separateGuides)
				prepare(contexts[1], kIlluminationRRSpecular);
		}

		uint32_t Dispatch(ID3D12GraphicsCommandList* commands, const IlluminationFilterInputs& inputs)
		{
			if (!contexts[0] && !contexts[1])
				return 0;
			const bool reset = inputs.reset || lastFrame + 1 != inputs.frame || lastScope != inputs.scope;
			lastFrame = inputs.frame;
			lastScope = inputs.scope;
			const auto& camera = globals::game::frameBufferCached.nonVR;
			const auto view = camera.CameraView.Transpose();
			const auto projection = camera.CameraProjUnjittered.Transpose();
			const auto& previous = camera.CameraPreviousPosAdjust;
			const auto& position = camera.CameraPosAdjust;
			const FfxApiFloatCoords3D delta{ previous.x - position.x, previous.y - position.y, previous.z - position.z };
			const auto* graphics = globals::game::graphicsState;
			constexpr float kSampleOffset = 0.5f * (kIlluminationScale - 1) / kIlluminationScale;
			const float jitterX = graphics->projectionPosScaleX * float(width) * 0.5f + kSampleOffset;
			const float jitterY = -graphics->projectionPosScaleY * float(height) * 0.5f + kSampleOffset;

			const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
			uint32_t success = 0;
			for (auto& entry : contexts) {
				if (!entry || !entry->rr.ActiveMask())
					continue;
				auto& context = *entry;
				const auto run = [&](uint32_t resolve) {
					const Constants params{ width, height, context.mask, context.mask & checker, inputs.frame, resolve };
					ID3D12DescriptorHeap* heaps[]{ context.heap.get() };
					commands->SetDescriptorHeaps(1, heaps);
					commands->SetComputeRootSignature(root.get());
					commands->SetPipelineState(pipeline.get());
					commands->SetComputeRootDescriptorTable(0, context.heap->GetGPUDescriptorHandleForHeapStart());
					commands->SetComputeRoot32BitConstants(1, kWords, &params, 0);
					commands->Dispatch((width + kIlluminationGroup - 1) / kIlluminationGroup,
						(height + kIlluminationGroup - 1) / kIlluminationGroup, 1);
				};
				commands->ResourceBarrier(1, &barrier);
				run(0);
				commands->ResourceBarrier(1, &barrier);
				const auto result = context.rr.Dispatch(commands, inputs.frame, reset, jitterX, jitterY, delta, &view, &projection);
				commands->ResourceBarrier(1, &barrier);
				if (result != ToSdkSignals(context.mask)) {
					logger::warn("[Raytraced Illumination] FSR RR {} dispatch failed (FFX {}). Keeping raw samples.",
						SignalName(context.mask), context.rr.groups.front().status);
					continue;
				}
				run(1);
				commands->ResourceBarrier(1, &barrier);
				success |= context.mask;
			}
			return success;
		}
	};

	uint32_t IlluminationRegeneration::Record(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
		const IlluminationFilterInputs& inputs, std::shared_ptr<void>& retain) noexcept
	{
		retain.reset();
		const uint32_t signals = inputs.signals & kAll;
		const uint32_t checker = inputs.checker & signals;
		if (!signals || !inputs.receivers || !inputs.diffuse || !inputs.specular || !inputs.distances) {
			active.reset();
			return 0;
		}
		CS_GPU_PASS("RaytracedIllumination::RayRegeneration");
		try {
			const bool separate = inputs.waterReflections && signals == kAll;
			if (!active || active->signals != signals || active->checker != checker || active->separateGuides != separate) {
				active = std::make_shared<State>();
				active->signals = signals;
				active->checker = checker;
				active->separateGuides = separate;
				active->Initialize(device, inputs);
			}
			retain = active;
			return active->Dispatch(commands, inputs);
		} catch (const std::exception& e) {
			logger::warn("[Raytraced Illumination] FSR RR unavailable for mask {}: {}. Keeping raw samples.", signals, e.what());
			return 0;
		}
	}
}

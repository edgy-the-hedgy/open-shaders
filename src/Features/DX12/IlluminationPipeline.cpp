#include "IlluminationPipeline.h"

#include "NativeResourceUpload.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <cstring>
#include <directx/d3dx12.h>
#include <stdexcept>

namespace DX12Native
{
	namespace
	{
		constexpr size_t kMaxProgramBytes = 4 * VideoMemoryBudget::kMiB;
		constexpr size_t kRecordStride = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
		constexpr UINT kIdentifierBytes = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
		constexpr UINT kBouncePayloadBytes = sizeof(float) * (1 + 2 + 9) + sizeof(uint32_t) * 2;
		constexpr UINT kTriangleAttributeBytes = sizeof(float) * 2;
		constexpr UINT kRayDepth = 1;
		enum Record : size_t
		{
			Generation,
			Miss,
			HitGroup,
			RecordCount
		};
		constexpr std::array<const wchar_t*, RecordCount> kNames{ L"IlluminationRayGen", L"IlluminationMiss", L"IlluminationHitGroup" };
	}

	void IlluminationPipeline::Initialize(ID3D12Device* device, ID3D12RootSignature* root)
	{
		ZoneScopedN("DX12::Illumination::CreateDXRState");
		winrt::com_ptr<ID3D12Device5> dxr;
		DX::ThrowIfFailed(device->QueryInterface(IID_PPV_ARGS(dxr.put())));
		const auto code = Util::FileHelpers::ReadBoundedBinary(
			Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "IlluminationPipeline.dxil", kMaxProgramBytes);
		const D3D12_SHADER_BYTECODE bytecode{ code.data(), code.size() };
		CD3DX12_STATE_OBJECT_DESC description(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
		description.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>()->SetDXILLibrary(&bytecode);
		auto* group = description.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
		group->SetHitGroupExport(kNames[HitGroup]);
		group->SetHitGroupType(D3D12_HIT_GROUP_TYPE_TRIANGLES);
		group->SetAnyHitShaderImport(L"IlluminationAnyHit");
		group->SetClosestHitShaderImport(L"IlluminationClosestHit");
		description.CreateSubobject<CD3DX12_GLOBAL_ROOT_SIGNATURE_SUBOBJECT>()->SetRootSignature(root);
		description.CreateSubobject<CD3DX12_RAYTRACING_SHADER_CONFIG_SUBOBJECT>()->Config(kBouncePayloadBytes, kTriangleAttributeBytes);
		description.CreateSubobject<CD3DX12_RAYTRACING_PIPELINE_CONFIG_SUBOBJECT>()->Config(kRayDepth);
		DX::ThrowIfFailed(dxr->CreateStateObject(description, IID_PPV_ARGS(state.put())));
		state->SetName(L"RaytracedIllumination::Pipeline");

		winrt::com_ptr<ID3D12StateObjectProperties> properties;
		DX::ThrowIfFailed(state->QueryInterface(IID_PPV_ARGS(properties.put())));
		std::array<std::byte, RecordCount * kRecordStride> records{};
		for (size_t i = 0; i < kNames.size(); ++i) {
			const auto* identifier = properties->GetShaderIdentifier(kNames[i]);
			if (!identifier)
				throw std::runtime_error("Missing illumination shader identifier");
			std::memcpy(records.data() + i * kRecordStride, identifier, kIdentifierBytes);
		}
		table = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(records.size()),
			D3D12_RESOURCE_STATE_GENERIC_READ, L"RaytracedIllumination::ShaderTable");
		Util::WriteNativeUpload(table.get(), records.data(), records.size());
	}

	bool IlluminationPipeline::Dispatch(ID3D12Device* device, ID3D12RootSignature* root, ID3D12GraphicsCommandList* list,
		uint32_t width, uint32_t height)
	{
		if (unavailable)
			return false;
		ZoneScopedN("DX12::Illumination::DispatchRays");
		try {
			winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
			DX::ThrowIfFailed(list->QueryInterface(IID_PPV_ARGS(commands.put())));
			if (!state)
				Initialize(device, root);
			const auto address = table->GetGPUVirtualAddress();
			D3D12_DISPATCH_RAYS_DESC rays{};
			rays.RayGenerationShaderRecord = { address + Generation * kRecordStride, kIdentifierBytes };
			rays.MissShaderTable = { address + Miss * kRecordStride, kIdentifierBytes, kIdentifierBytes };
			rays.HitGroupTable = { address + HitGroup * kRecordStride, kIdentifierBytes, kIdentifierBytes };
			rays.Width = width;
			rays.Height = height;
			rays.Depth = 1;
			commands->SetPipelineState1(state.get());
			commands->DispatchRays(&rays);
			return true;
		} catch (const std::exception& error) {
			logger::warn("[Raytraced Illumination] DXR pipeline unavailable: {}. Using RayQuery until reset.", error.what());
			unavailable = true;
			return false;
		}
	}
}

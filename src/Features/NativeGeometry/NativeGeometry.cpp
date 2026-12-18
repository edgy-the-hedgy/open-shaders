#include "NativeGeometry.h"

#include "Features/DX12/DX12NativeAcceleration.h"
#include "Features/DX12/VideoMemoryBudget.h"
#include "Features/DX12/NativeResourceUpload.h"
#include "Utils/TracyZones.h"

#include <directx/d3dx12.h>

namespace NativeGeometry
{
	void Builder::Append(const DX12::Shape& shape, const DX12Native::BottomLevel& bottom)
	{
		auto& record = records.emplace_back();
		const auto stableIdentity = shape.runtimeObjectKey ? shape.runtimeObjectKey : shape.identity;
		record.stableIdentityLow = uint32_t(stableIdentity);
		record.stableIdentityHigh = uint32_t(stableIdentity >> 32);
		record.transform = shape.transform;
		record.previousTransform = shape.previousTransform;
		if (shape.previousTransformValid)
			record.flags |= kGeometryHasPreviousTransform;
		record.materialIdentityLow = uint32_t(shape.material.identity);
		record.materialIdentityHigh = uint32_t(shape.material.identity >> 32);
		if (shape.alphaBaked) {
			record.flags |= kGeometryAlphaBaked;
			++alpha;
		}
		if (!bottom.renderGeometry || !bottom.shape || bottom.shape->mesh != shape.mesh ||
			bottom.shape->positions.size() != shape.positions.size() || bottom.shape->indices.size() != shape.indices.size() ||
			shape.positions.empty() || shape.indices.empty() ||
			shape.positions.size() > UINT32_MAX || shape.indices.size() > UINT32_MAX)
			return;
		const auto size = bottom.renderGeometry->GetDesc().Width;
		const uint64_t vertices = uint64_t(shape.positions.size()) * sizeof(float3);
		const uint64_t indices = uint64_t(shape.indices.size()) * sizeof(uint32_t);
		if (size > UINT32_MAX || bottom.vertexOffset > size || vertices > size - bottom.vertexOffset ||
			bottom.indexOffset > size || indices > size - bottom.indexOffset)
			return;
		const auto [found, inserted] = bufferIndices.try_emplace(bottom.renderGeometry.get(), uint32_t(buffers.size()));
		if (inserted)
			buffers.push_back(bottom.renderGeometry);
		record.bufferIndex = found->second;
		record.vertexOffset = uint32_t(bottom.vertexOffset);
		record.indexOffset = uint32_t(bottom.indexOffset);
		record.vertexCount = uint32_t(shape.positions.size());
		record.triangleCount = uint32_t(shape.indices.size() / 3);
		record.flags |= kGeometryHasTriangles;
		++supported;
		if (shape.attributes && !shape.attributes->vertices.empty() && shape.attributes->vertices.size() <= UINT32_MAX &&
			(shape.alphaBaked ? shape.alphaProvenance && shape.alphaProvenance->triangles.size() == record.triangleCount :
				shape.attributes->vertices.size() == shape.positions.size())) {
			attributeRecords.push_back(uint32_t(records.size() - 1));
			attributeMeshes.push_back(shape.attributes);
			alphaProvenance.push_back(shape.alphaProvenance);
			materialTextures.Bind(record, shape.material);
		}
	}

	std::shared_ptr<const Publication> Builder::Finish(ID3D12Device* device)
	{
		ZoneScopedN("NativeGeometry::Publish");
		if (!device || !supported || records.empty())
			return {};
		try {
			const auto bytes = uint64_t(records.size()) * sizeof(SurfaceRecord);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
			const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
			if (!allocation || allocation == UINT64_MAX ||
				allocation > DX12Native::VideoMemoryBudget{}.Query(device, 0).effectiveBytes)
				return {};
			auto result = std::make_shared<Publication>();
			result->table = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, desc,
				D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeGeometry::SurfaceTable");
			// Compact immutable attribute streams separately from intersection geometry.
			// Deduplicate repeated decoded meshes within the publication.
			uint64_t attributeBytes = 0;
			std::unordered_map<const AttributeMesh*, uint32_t> offsets;
			for (const auto& mesh : attributeMeshes) {
				if (offsets.contains(mesh.get()))
					continue;
				if (mesh->Bytes() > UINT32_MAX - attributeBytes) {
					attributeBytes = 0;
					break;
				}
				offsets.emplace(mesh.get(), uint32_t(attributeBytes));
				attributeBytes += mesh->Bytes();
			}
			std::unordered_map<const AlphaProvenance*, uint32_t> provenanceOffsets;
			if (attributeBytes) {
				for (const auto& provenance : alphaProvenance) {
					if (!provenance || provenanceOffsets.contains(provenance.get()))
						continue;
					if (provenance->Bytes() > UINT32_MAX - attributeBytes) {
						attributeBytes = 0;
						break;
					}
					provenanceOffsets.emplace(provenance.get(), uint32_t(attributeBytes));
					attributeBytes += provenance->Bytes();
				}
			}
			if (attributeBytes) {
				const auto attrDesc = CD3DX12_RESOURCE_DESC::Buffer(attributeBytes);
				const auto attrAllocation = device->GetResourceAllocationInfo(0, 1, &attrDesc).SizeInBytes;
				if (attrAllocation && attrAllocation != UINT64_MAX && attrAllocation <= DX12Native::VideoMemoryBudget{}.Query(device, 0).effectiveBytes) {
					auto attributes = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, attrDesc,
						D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeGeometry::Attributes");
					Util::NativeUploadMapping mapping(attributes.get());
					for (const auto& [mesh, offset] : offsets) {
						mapping.Write(offset, mesh->vertices.data(), size_t(mesh->VertexBytes()));
						if (!mesh->landWeights.empty())
							mapping.Write(offset + mesh->VertexBytes(), mesh->landWeights.data(), size_t(mesh->Bytes() - mesh->VertexBytes()));
					}
					for (const auto& [provenance, offset] : provenanceOffsets)
						mapping.Write(offset, provenance->triangles.data(), size_t(provenance->Bytes()));
					const auto bufferIndex = uint32_t(buffers.size());
					buffers.push_back(std::move(attributes));
					for (size_t i = 0; i < attributeRecords.size(); ++i) {
						auto& record = records[attributeRecords[i]];
						record.attributeBuffer = bufferIndex;
						record.attributeOffset = offsets.at(attributeMeshes[i].get());
						record.attributeVertexCount = uint32_t(attributeMeshes[i]->vertices.size());
						if (alphaProvenance[i])
							record.alphaProvenanceOffset = provenanceOffsets.at(alphaProvenance[i].get());
						record.flags |= attributeMeshes[i]->flags;
						if (!attributeMeshes[i]->landWeights.empty())
							record.landWeightOffset = record.attributeOffset + uint32_t(attributeMeshes[i]->VertexBytes());
					}
					result->attributeSurfaces = uint32_t(attributeRecords.size());
					result->attributeBytes = attrAllocation;
				}
			}
			result->diffusePaths = std::move(materialTextures.paths);
			result->linearTextures = std::move(materialTextures.linear);
			result->usesWaterFlow = materialTextures.usesWaterFlow;
			Util::WriteNativeUpload(result->table.get(), records.data(), size_t(bytes));
			result->surfaces = uint32_t(records.size());
			result->supportedSurfaces = supported;
			result->alphaSurfaces = alpha;
			result->tableBytes = allocation;
			for (const auto& buffer : buffers) {
				const auto resource = buffer->GetDesc();
				result->geometryBytes += device->GetResourceAllocationInfo(0, 1, &resource).SizeInBytes;
			}
			result->buffers = std::move(buffers);
			TracyPlot("NativeGeometry.surfaceCount", int64_t(result->surfaces));
			TracyPlot("NativeGeometry.geometryBytes", int64_t(result->geometryBytes));
			return result;
		} catch (const std::exception& error) {
			logger::warn("[NativeGeometry] Surface table unavailable: {}", error.what());
			return {};
		}
	}
}

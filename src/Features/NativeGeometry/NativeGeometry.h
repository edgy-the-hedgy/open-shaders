#pragma once

#include "../../../package/Shaders/Common/NativeGeometryABI.hlsli"
#include "NativeGeometryData.h"
#include "../NativeMaterials/MaterialBindings.h"

#include <d3d12.h>
#include <memory>
#include <unordered_map>
#include <vector>
#include <winrt/base.h>

namespace DX12 { struct Shape; }
namespace DX12Native { struct BottomLevel; }

namespace NativeGeometry
{
	// Immutable surface table indexed exactly as the associated static TLAS.
	// Each unique geometry batch is retained once; BLAS construction and
	// native material consumers share the same position/index allocation.
	struct Publication
	{
		winrt::com_ptr<ID3D12Resource> table;
		std::vector<winrt::com_ptr<ID3D12Resource>> buffers;
		uint32_t surfaces = 0, supportedSurfaces = 0, alphaSurfaces = 0, attributeSurfaces = 0;
		std::vector<std::string> diffusePaths;
		std::vector<uint8_t> linearTextures;
		bool usesWaterFlow = false;
		uint64_t geometryBytes = 0, tableBytes = 0, attributeBytes = 0;
	};

	class Builder
	{
	public:
		void Append(const DX12::Shape& shape, const DX12Native::BottomLevel& bottom);
		std::shared_ptr<const Publication> Finish(ID3D12Device* device);

	private:
		std::vector<SurfaceRecord> records;
		std::vector<winrt::com_ptr<ID3D12Resource>> buffers;
		std::unordered_map<ID3D12Resource*, uint32_t> bufferIndices;
		std::vector<std::shared_ptr<const AttributeMesh>> attributeMeshes;
		std::vector<std::shared_ptr<const AlphaProvenance>> alphaProvenance;
		std::vector<uint32_t> attributeRecords;
		NativeMaterials::TextureBindings materialTextures;
		uint32_t supported = 0, alpha = 0;
	};
}

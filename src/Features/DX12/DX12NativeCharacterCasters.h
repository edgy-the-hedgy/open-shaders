#pragma once
#include "NativeResourceUpload.h"
#include "NativeStats.h"
#include "../NativeGeometry/NativeGeometryCapture.h"
#include "../FurShells.h"

#include "../../../package/Shaders/Common/NativeGeometryMasks.hlsli"
#include "AdaptiveWorkloadBudget.h"
#include "AlphaBakeCapture.h"
#include "CharacterTopologyPolicy.h"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "GpuPass.h"
#include "GraphicsBackend.h"
#include "NativePipelineStartup.h"
#include "NativePipelineCache.h"
#include "GraphicsInterop.h"
#include "IlluminationMaterialCapture.h"
#include "NativeCasterBounds.h"
#include "NativeGeometryPolicy.h"
#include "ScenePrepMath.h"
#include "../NativeGeometry/NativePlacement.h"
#include "../NativeGeometry/CharacterReconciliation.h"
#include "RE/B/BSAtomic.h"
#include "RE/B/BGSBipedObjectForm.h"
#include "RE/B/BipedAnim.h"
#include "RE/B/BGSTextureSet.h"
#include "RE/N/NiSwitchNode.h"
#include "RE/P/PlayerCamera.h"
#include "RE/B/BSDynamicTriShape.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSMeshLODTriShape.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESObjectARMO.h"
#include "RE/T/TESObjectARMA.h"
#include "RE/T/TESNPC.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESWorldSpace.h"
#include "../CharacterRainSurfaces.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"
#include "Utils/SkinnedMesh.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"
#include <DirectXPackedVector.h>
#include <directx/d3dx12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <map>
#include <optional>
#include <memory>
#include <mutex>
#include <ranges>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace DX12Native
{
	// Frame-local world-space acceleration publication. Rendering metadata is optional and only captured in Full Native.
	struct CharacterPart
	{
		uintptr_t objectIdentity = 0, nameIdentity = 0, sourceVertices = 0;
		uintptr_t skinBinding = 0;
		uintptr_t HistorySource() const { return skinBinding ? skinBinding : sourceVertices; }
		std::array<float, 12> sourcePose{};
		uint32_t actorIdentity = 0, equipmentSlot = UINT32_MAX;
		uint64_t localTopology = 0;
		uint32_t shellIndex = 0, shellCount = 0;
		std::shared_ptr<const NativeGeometry::FurMotion> furMotion;
		bool activeEquipment = false, rainSurface = false, heldWeapon = false;
		uint32_t firstPrimitive = 0, primitiveCount = 0, firstVertex = 0, vertexCount = 0;
		std::shared_ptr<const NativeGeometry::AttributeMesh> attributes;
		NativeGeometry::MaterialSource material;
		bool bindPose = false; // UV/color are valid; normals still require pose transformation.
		bool alphaTest = false, vertexAlpha = false;
		uint32_t alphaComparison = 6u;
		float alphaThreshold = 0, materialAlpha = 1;
		uint64_t Bytes() const { return sizeof(CharacterPart) + (furMotion ? sizeof(NativeGeometry::FurMotion) : 0) + (attributes ? attributes->Bytes() : 0) + material.Bytes(); }
	};

	struct CharacterAttributes
	{
		winrt::com_ptr<ID3D12Resource> buffer;
		std::vector<uint32_t> offsets;
		bool posed = false;
	};

	// Only the producer uploads vertex attributes. Combined TLAS publications
	// share the immutable streams rather than copying all actor vertices again.
	inline std::shared_ptr<const CharacterAttributes> PublishCharacterAttributes(ID3D12Device* device,
		const std::shared_ptr<const std::vector<CharacterPart>>& parts,
		const std::shared_ptr<const CharacterAttributes>& reusable = {})
	{
		if (!device || !parts || parts->empty())
			return {};
		try {
			auto result = std::make_shared<CharacterAttributes>();
			result->offsets.resize(parts->size(), UINT32_MAX);
			uint64_t bytes = 0;
			for (size_t i = 0; i < parts->size(); ++i) {
				const auto& part = (*parts)[i];
				if (!part.attributes || !part.vertexCount || part.attributes->vertices.size() != part.vertexCount)
					continue;
				if (part.attributes->Bytes() > UINT32_MAX - bytes)
					return {};
				result->offsets[i] = uint32_t(bytes);
				bytes += part.attributes->Bytes();
			}
			if (!bytes)
				return {};
			if (reusable && reusable.use_count() == 1 && reusable->buffer && reusable->buffer->GetDesc().Width >= bytes) {
				result->buffer = reusable->buffer;
			} else {
				const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
				const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (!allocation || allocation == UINT64_MAX || allocation > VideoMemoryBudget{}.Query(device, 0).effectiveBytes)
					return {};
				result->buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, desc,
					D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeGeometry::CharacterAttributes");
			}
			Util::NativeUploadMapping mapping(result->buffer.get());
			for (size_t i = 0; i < parts->size(); ++i) {
				if (result->offsets[i] == UINT32_MAX)
					continue;
				const auto& attributes = *(*parts)[i].attributes;
				mapping.Write(result->offsets[i], attributes.vertices.data(), size_t(attributes.VertexBytes()));
				if (!attributes.landWeights.empty())
					mapping.Write(result->offsets[i] + attributes.VertexBytes(), attributes.landWeights.data(), size_t(attributes.Bytes() - attributes.VertexBytes()));
			}
			return result;
		} catch (const std::exception& error) {
			logger::warn("[NativeGeometry] Character attributes unavailable: {}", error.what());
			return {};
		}
	}

	struct CharacterSurface
	{
		enum class Kind : uint8_t { NPCGroup, PlayerGroup, RigidMover, WorldBody, ViewModel };
		Kind kind = Kind::NPCGroup;
		uint32_t triangleCount = 0;
		uintptr_t objectIdentity = 0; // Opaque session identity, never dereferenced by a consumer.
		std::array<float, 12> transform{};
		uint64_t deformationTopology = 0;
		std::shared_ptr<const std::vector<CharacterPart>> partRecords;
		winrt::com_ptr<ID3D12Resource> renderPositions, renderIndices;
		std::shared_ptr<const CharacterAttributes> renderAttributes;
		uint32_t vertexCount = 0;
		winrt::com_ptr<ID3D12Resource> bindVertices;
		std::shared_ptr<const DX12::IlluminationCapture> illumination;
	};

	/** @brief Frame-local world-space caster scene with optional Full Native rendering data. */
	struct CharacterCasterFrame
	{
		uint32_t frame = UINT32_MAX, scope = 0, parts = 0, vertices = 0, triangles = 0;
		uint64_t allocationBytes = 0, readyValue = 0;
		uint32_t allowedAge = 0, rigidInstances = 0, actorRefits = 0;
		std::vector<uintptr_t> rigidIdentities;
		bool validateSourceAge = false, nonOpaqueActor = false, viewModel = false, worldBody = false;
		uint8_t VisibilityMask() const
		{
			if (viewModel)
				return uint8_t(kDynamicViewModel);
			return uint8_t((worldBody ? kDynamicWorldBody : kDynamicReceiver) | kDynamicCaster);
		}
		std::vector<uint32_t> topologyIndices;
		std::vector<D3D12_RAYTRACING_INSTANCE_DESC> moverInstances;
		uint32_t moverRefits = 0;
		bool allowMoverRefit = false;
		std::vector<CharacterSurface> surfaces; // Exactly TLAS instance order, one BLAS geometry per record.
		CasterBounds bounds;
		std::shared_ptr<const CharacterCasterFrame> actorSource, playerSource, worldBodySource;
		std::vector<winrt::com_ptr<ID3D12Resource>> rigidResources;
		winrt::com_ptr<ID3D12Fence> readyFence;
		winrt::com_ptr<ID3D12Resource> acceleration, bottom, positions, scratch, bind, palette, indices, instance;
		winrt::com_ptr<ID3D12Resource> bindAttributes, posedAttributes;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		Stats::GpuTimeline<> gpu;

		/** @brief Reports whether this frame was submitted for the given frame and scope. */
		bool Submitted(uint32_t expectedFrame, uint32_t expectedScope) const
		{
			return CharacterPoseWithinAge(expectedFrame, frame, allowedAge) && scope == expectedScope && acceleration && readyFence &&
			       readyValue != 0 && readyValue != UINT64_MAX && readyFence->GetCompletedValue() != UINT64_MAX &&
			       (!validateSourceAge || ((!actorSource || actorSource->Submitted(expectedFrame, expectedScope)) &&
			                                  (!playerSource || playerSource->Submitted(expectedFrame, expectedScope)) &&
			                                  (!worldBodySource || worldBodySource->Submitted(expectedFrame, expectedScope))));
		}
	};

	/** @brief Captures rigid movers and skinned actors as native character casters. */
	class NativeCharacterCasters
	{
		static winrt::com_ptr<ID3D12Resource> Buffer(ID3D12Device* device, uint64_t bytes,
			D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags, const wchar_t* name)
		{
			return Util::CreateNativeResource(device, heap, CD3DX12_RESOURCE_DESC::Buffer(bytes, flags), state, name);
		}
		template <class T>
		static winrt::com_ptr<ID3D12Resource> Table(ID3D12Device* device, const std::vector<T>& values, const wchar_t* name)
		{
			auto result = Buffer(device, values.size() * sizeof(T), D3D12_HEAP_TYPE_UPLOAD,
				D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, name);
			UpdateTable(result.get(), values);
			return result;
		}
		// The optional third group is an unprojected body for shadows and
		// secondary rays while the primary camera sees first-person arms.
		static constexpr uint32_t kWorldBodyGroup = 2, kActorGroupCount = 3;
		static constexpr uint32_t kMaxActors = 24, kMaxParts = 128, kMaxVertices = 262144,
								  kMaxIndices = 786432, kMaxBones = 8192, kMaxPartitions = 64;
		struct Vertex
		{
			std::array<float, 3> position;
			std::array<uint32_t, 4> bones;
			std::array<float, 4> weights;
		};
		using Bone = std::array<float, 12>;
		static_assert(sizeof(Vertex) == NativeGeometry::kCharacterBindStride && sizeof(Bone) == 48);

		struct CachedInfluence
		{
			std::array<uint8_t, 12> packed{};
			std::array<uint32_t, 4> bones{};
			std::array<float, 4> weights{};
			uint8_t acceptedLanes = 0;
			bool initialized = false, valid = false;
		};

		struct InfluenceCache
		{
			struct Part
			{
				uintptr_t geometry = 0;
				std::vector<bool> validBones, validVertices;
				std::vector<CachedInfluence> vertices;
				std::vector<CharacterPartitionCache> partitions;
				std::vector<std::array<float, 3>> decodedPositions;
				std::vector<std::array<uint8_t, 12>> decodedInfluences;
				std::vector<Vertex> decodedVertices;
				std::vector<uint32_t> decodedIndices;
				CasterBounds decodedBounds;
				uint32_t decodedVertexBase = 0, decodedBoneBase = 0;
				size_t decodedIndexBase = 0, indexCount = 0;

				void ClearDecoded()
				{
					decodedPositions.clear();
					decodedInfluences.clear();
					decodedVertices.clear();
					decodedIndices.clear();
				}
			};
			std::array<Part, kMaxParts> parts;
			size_t vertexCount = 0, indexCount = 0;

			void ClearTopology(Part& part)
			{
				indexCount -= part.indexCount;
				part.indexCount = 0;
				part.partitions.clear();
				part.validVertices.clear();
				part.ClearDecoded();
			}

			void PrepareTopology(Part& part, uint32_t partitionCount, const std::vector<bool>& valid)
			{
				if (part.partitions.size() == partitionCount && part.validVertices == valid)
					return;
				ClearTopology(part);
				try {
					part.validVertices = valid;
					part.partitions.resize(partitionCount);
				} catch (...) {
					ClearTopology(part);
				}
			}

			void Remember(Part& part, uint32_t ordinal, std::span<const uint16_t> source, std::vector<uint16_t>& validated)
			{
				auto& partition = part.partitions[ordinal];
				const size_t oldCount = partition.source.size();
				if (source.size() > kMaxIndices - (indexCount - oldCount))
					return;
				try {
					CharacterPartitionCache next;
					next.source.assign(source.begin(), source.end());
					next.validated = validated;
					partition = std::move(next);
					indexCount = indexCount - oldCount + source.size();
					part.indexCount = part.indexCount - oldCount + source.size();
				} catch (...) {}
			}

			Part* Prepare(uint32_t ordinal, uintptr_t geometry, size_t count, const std::vector<bool>& validBones)
			{
				if (ordinal >= parts.size())
					return nullptr;
				auto& part = parts[ordinal];
				if (part.geometry == geometry && part.vertices.size() == count && part.validBones == validBones)
					return &part;
				vertexCount -= part.vertices.size();
				ClearTopology(part);
				part = {};
				if (count > kMaxVertices - vertexCount)
					return nullptr;
				try {
					part.validBones = validBones;
					part.vertices.resize(count);
					part.geometry = geometry;
					vertexCount += count;
					return &part;
				} catch (...) {
					part = {};
					return nullptr;
				}
			}

			void Trim(uint32_t usedParts)
			{
				for (size_t i = usedParts; i < parts.size(); ++i) {
					vertexCount -= parts[i].vertices.size();
					ClearTopology(parts[i]);
					parts[i] = {};
				}
			}
		};

		static void DecodeInfluence(CachedInfluence& influence, const uint8_t* data, const std::vector<bool>& validBones)
		{
			std::memcpy(influence.packed.data(), data, influence.packed.size());
			influence.initialized = true;
			influence.valid = false;
			influence.bones = {};
			influence.weights = {};
			influence.acceptedLanes = 0;
			std::array<uint16_t, 4> packedWeights{};
			std::memcpy(packedWeights.data(), data, sizeof(packedWeights));
			const auto* indices = data + sizeof(packedWeights);
			float total = 0;
			for (size_t lane = 0; lane < influence.weights.size(); ++lane) {
				const auto bone = indices[lane];
				const float weight = DirectX::PackedVector::XMConvertHalfToFloat(packedWeights[lane]);
				if (!std::isfinite(weight) || weight <= 0 || bone >= validBones.size() || !validBones[bone])
					continue;
				influence.acceptedLanes |= uint8_t(1u << lane);
				influence.bones[lane] = bone;
				influence.weights[lane] = weight;
				total += weight;
			}
			if (!std::isfinite(total) || total <= 1e-6f)
				return;
			for (auto& weight : influence.weights)
				weight /= total;
			influence.valid = true;
		}

		struct ActorBuildSizing
		{
			uint32_t vertices = 0, indices = 0, bones = 0;
			bool nonOpaque = false;
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bottom{}, top{};
			uint64_t scratchBytes = 0, allocationBytes = 0;
		};

		struct Snapshot
		{
			struct BoundPart
			{
				uint32_t firstVertex = 0, vertexCount = 0, firstBone = 0, boneCount = 0;
				std::vector<bool> validVertices, validBones;
				CasterBounds local;
				bool hasLocal = false;
			};
			std::vector<Vertex> vertices;
			std::vector<Bone> bones;
			std::vector<uint32_t> indices;
			std::vector<BoundPart> boundParts;
			std::vector<CharacterPart> partRecords;
			std::shared_ptr<DX12::IlluminationCapture> illumination;
			size_t rootParts = 0, rootVertices = 0, rootIndices = 0, rootBones = 0;
			double furMargin = 0.0;

			void AppendIllumination(DX12::IlluminationCapture&& part, size_t indexBase, uint32_t firstVertex, uint32_t vertexCount)
			{
				if (!illumination)
					illumination = std::make_shared<DX12::IlluminationCapture>();
				illumination->Append(std::move(part), uint32_t(indexBase / 3), firstVertex, vertexCount);
			}

			void DropShells()
			{
				partRecords.resize(rootParts);
				vertices.resize(rootVertices);
				indices.resize(rootIndices);
				bones.resize(rootBones);
				for (auto& part : partRecords)
					part.shellCount = 0;
				furMargin = 0.0;
			}
			uint64_t MetadataBytes() const {
				uint64_t bytes = illumination ? illumination->Bytes() : 0;
				for (const auto& part : partRecords)
					bytes += part.Bytes();
				return bytes;
			}
			uint32_t parts = 0, rejected = 0, reusedTopology = 0;

			CasterBounds Bounds() const
			{
				CasterBounds bounds;
				for (const auto& part : boundParts) {
					auto local = part.local;
					if (!part.hasLocal)
						for (uint32_t i = 0; i < part.vertexCount; ++i)
							if (part.validVertices.empty() || part.validVertices[i])
								local.IncludePoint(vertices[part.firstVertex + i].position);
					for (uint32_t i = 0; i < part.boneCount; ++i)
						if (part.validBones.empty() || part.validBones[i])
							bounds.Include(CasterBounds::Transform(local, bones[part.firstBone + i]));
				}
				for (size_t axis = 0; axis < 3; ++axis) {
					bounds.lower[axis] -= furMargin;
					bounds.upper[axis] += furMargin;
				}
				return bounds;
			}
		};

		struct SkinPartInput
		{
			uintptr_t geometry = 0;
			std::vector<std::array<float, 3>> positions;
			std::vector<std::array<uint8_t, 12>> influences;
			std::vector<Bone> bones;
			std::vector<bool> validBones;
			std::vector<std::vector<uint16_t>> partitions;
			std::optional<CharacterPart> renderingPart;
			std::unique_ptr<DX12::IlluminationSource> illumination;
			// Engine capture owns the bytes. Tangent decoding, deinterleaving and
			// influence validation use no engine pointers on the worker.
			std::vector<uint8_t> packedVertices, packedPositions;
			std::vector<uint16_t> rigidIndices;
			RE::NiBound rigidBound{};
			NativeGeometry::AttributeLayout layout{};
			uint32_t stride = 0, influenceOffset = 0;

			uint32_t CoverageFlags() const
			{
				if (stride < sizeof(uint32_t))
					return 0;
				uint32_t flags = 0;
				if (layout.uv <= stride - sizeof(uint32_t))
					flags |= NativeGeometry::kGeometryHasUV;
				if (layout.color <= stride - sizeof(uint32_t))
					flags |= NativeGeometry::kGeometryHasColor;
				return flags;
			}

			void Unpack()
			{
				if (packedVertices.empty() || illumination)
					return;
				const auto count = uint32_t(packedVertices.size() / stride);
				renderingPart->attributes = NativeGeometry::DecodeAttributes(packedVertices.data(), count, stride, layout,
					packedPositions.empty() ? nullptr : packedPositions.data());
				const auto* source = packedPositions.empty() ? packedVertices.data() : packedPositions.data();
				const auto positionStride = packedPositions.empty() ? stride : 16u;
				positions.resize(count);
				influences.resize(count);
				for (uint32_t i = 0; i < count; ++i) {
					std::memcpy(positions[i].data(), source + size_t(i) * positionStride, sizeof(positions[i]));
					std::memcpy(influences[i].data(), packedVertices.data() + size_t(i) * stride + influenceOffset, influences[i].size());
				}
				std::vector<uint8_t>{}.swap(packedVertices);
				std::vector<uint8_t>{}.swap(packedPositions);
			}

			size_t Bytes() const
			{
				size_t bytes = packedVertices.size() + packedPositions.size() + rigidIndices.size() * sizeof(uint16_t) +
				               positions.size() * sizeof(positions.front()) + influences.size() * sizeof(influences.front()) +
				               bones.size() * sizeof(Bone) + validBones.size() + partitions.size() * sizeof(partitions.front());
				for (const auto& partition : partitions)
					bytes += partition.size() * sizeof(uint16_t);
				return bytes + (renderingPart ? renderingPart->Bytes() : 0) +
				       (illumination ? sizeof(DX12::IlluminationSource) + illumination->material.path.size() : 0);
			}
		};

		struct ActorPartInput
		{
			SkinPartInput skin;
			Snapshot rigid;
			bool valid = false;

			size_t Bytes() const
			{
				return skin.Bytes() + rigid.vertices.size() * sizeof(Vertex) + rigid.bones.size() * sizeof(Bone) +
				       rigid.indices.size() * sizeof(uint32_t) + rigid.MetadataBytes();
			}
		};

		struct ActorInput
		{
			Snapshot snapshot;
			std::vector<ActorPartInput> pendingParts;
			size_t slot = 0;
			uint32_t interval = 0, rejected = 0, observedActors = 0;
			bool attempted = false, admitted = false, empty = false, viewModel = false;
			uint64_t playerViewEpoch = 0;
			Bone projectionCorrection{};
			std::shared_ptr<CharacterCasterFrame> result;
			std::string failure;
		};

		struct NativeActorBackend
		{
			winrt::com_ptr<ID3D12Device> d3d12Device;
			winrt::com_ptr<ID3D12CommandQueue> commandQueue;
		};

		struct ActorWork
		{
			NativeActorBackend backend;
			std::weak_ptr<DX12::TaskScheduler> scheduler;
			uint32_t frame = 0, scope = 0;
			std::array<ActorInput, kActorGroupCount> inputs;
			std::atomic<uint32_t> readyGroups{ 0 };
			uint32_t harvestedGroups = 0;
			std::atomic<bool> started{ false }, done{ false };
		};

		static Bone Rows(const RE::NiTransform& transform)
		{
			Bone result{};
			for (uint32_t row = 0; row < 3; ++row)
				for (uint32_t col = 0; col < 3; ++col)
					result[row * 4 + col] = transform.rotate.entry[row][col] * transform.scale;
			result[3] = transform.translate.x;
			result[7] = transform.translate.y;
			result[11] = transform.translate.z;
			return result;
		}

		template <class T>
		static void UpdateTable(ID3D12Resource* resource, const std::vector<T>& values)
		{
			Util::WriteNativeUpload(resource, values.data(), values.size() * sizeof(T));
		}

		static bool Finite(const auto& values)
		{
			return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
		}

		static bool InsideBound(const RE::NiBound& bound, const std::array<float, 3>& p)
		{
			if (!std::isfinite(bound.radius) || bound.radius <= 0 || !Finite(p) ||
				!Finite(std::array{ bound.center.x, bound.center.y, bound.center.z }))
				return false;
			const float tolerance = bound.radius * 1.25f + 2.0f;
			const float x = p[0] - bound.center.x, y = p[1] - bound.center.y, z = p[2] - bound.center.z;
			return std::isfinite(tolerance) && x * x + y * y + z * z <= tolerance * tolerance;
		}

		// Reuse the static alpha capture convention; animated cutouts are evaluated at ray hits.
		static void CaptureRenderingMaterial(CharacterPart& part, const RE::BSShaderProperty* property,
			const RE::NiAlphaProperty* alpha, RE::BSGraphics::VertexDesc desc, RE::BSTextureSet* skinTextures = nullptr, bool actorMaterial = false, const RE::BSGeometry* geometry = nullptr, uint32_t pendingFlags = 0)
		{
			const auto* material = property ? property->material : nullptr;
			const auto flags = part.attributes ? part.attributes->flags : pendingFlags;
			const auto coverage = alpha && material && (flags & NativeGeometry::kGeometryHasUV) &&
				material->GetType() == RE::BSShaderMaterial::Type::kLighting ?
				DX12::CaptureAlphaBakeMaterial(*alpha, *static_cast<const RE::BSLightingShaderMaterialBase*>(material), desc, true, property) : std::nullopt;
			part.rainSurface = actorMaterial && CharacterRainSurfaces::IsCompatible(property, alpha);
			part.material = NativeGeometry::CaptureMaterial(material, coverage ? std::string_view(coverage->path) : std::string_view{},
				property, skinTextures, actorMaterial, geometry);
			if (part.material.kind == NativeMaterials::Kind::Water || NativeMaterials::IsTerrain(property))
				return;
			if (!coverage || part.material.diffusePath.empty())
				return;
			part.alphaTest = true;
			part.vertexAlpha = coverage->vertexAlpha && (flags & NativeGeometry::kGeometryHasColor);
			part.alphaThreshold = coverage->threshold;
			part.alphaComparison = coverage->comparison;
			part.materialAlpha = coverage->materialAlpha;
		}

		// Native receiver topology must match the engine-selected LOD, not the
		// entire index allocation. Legacy RT Shadows keeps its previous selection.
		static std::optional<std::pair<uint32_t, uint32_t>> RigidIndexSlice(
			RE::BSGeometry& geometry, uint32_t triangles, bool rendering)
		{
			if (rendering && geometry.GetType() == RE::BSGeometry::Type::kMeshLODTriShape) {
				const auto& counts = static_cast<const RE::BSMeshLODTriShape&>(geometry).GetMeshLODTriShapeRuntimeData().lodTriangleCounts;
				return DX12::ResolveMeshLODSlice(geometry.GetLODMode(), counts, triangles);
			}
			if (!triangles || triangles > UINT32_MAX / 3u)
				return std::nullopt;
			return std::pair{ 0u, triangles * 3u };
		}

		static bool DecodeRigidStream(Snapshot& out, bool captureBounds, const Bone& transform, const RE::NiBound& bound,
			const uint8_t* source, size_t stride, size_t count, const uint16_t* triangles, size_t indexCount)
		{
			if (out.bones.size() >= kMaxBones || count > kMaxVertices - out.vertices.size() ||
				indexCount > kMaxIndices - out.indices.size())
				return false;
			std::vector<Vertex> vertices;
			vertices.reserve(count);
			const uint32_t bone = uint32_t(out.bones.size()), base = uint32_t(out.vertices.size());
			for (size_t i = 0; i < count; ++i) {
				Vertex v{ {}, { bone, bone, bone, bone }, { 1, 0, 0, 0 } };
				std::memcpy(v.position.data(), source + i * stride, sizeof(v.position));
				if (!Finite(v.position))
					return false;
				vertices.push_back(v);
			}
			const size_t step = std::max<size_t>(1, count / 32);
			for (size_t i = 0; i < count; i += step) {
				const auto& v = vertices[i].position;
				std::array<float, 3> p{};
				for (uint32_t row = 0; row < 3; ++row)
					p[row] = transform[row * 4] * v[0] + transform[row * 4 + 1] * v[1] + transform[row * 4 + 2] * v[2] + transform[row * 4 + 3];
				if (!InsideBound(bound, p))
					return false;
			}
			std::vector<uint32_t> indices;
			indices.reserve(indexCount);
			for (size_t i = 0; i < indexCount; ++i) {
				const auto index = triangles[i];
				if (index >= count)
					return false;
				indices.push_back(base + index);
			}
			out.vertices.insert(out.vertices.end(), vertices.begin(), vertices.end());
			out.bones.push_back(transform);
			if (captureBounds)
				out.boundParts.push_back({ base, uint32_t(count), bone, 1u, {}, {} });
			out.indices.insert(out.indices.end(), indices.begin(), indices.end());
			++out.parts;
			return true;
		}

		static bool CaptureRigid(RE::BSGeometry& geometry, Snapshot& out, bool captureBounds, bool rendering, bool illumination,
			RE::BSTextureSet* skinTextures = nullptr, bool actorMaterial = false, SkinPartInput* deferred = nullptr)
		{
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if (!tri || !runtime.rendererData || !runtime.rendererData->rawVertexData ||
				!runtime.rendererData->rawIndexData || out.bones.size() >= kMaxBones)
				return false;
			auto desc = runtime.vertexDesc;
			const auto stride = desc.GetSize();
			const auto counts = tri->GetTrishapeRuntimeData();
			const auto slice = RigidIndexSlice(geometry, counts.triangleCount, rendering);
			if (!slice)
				return false;
			const size_t count = counts.vertexCount, indexCount = slice->second;
			auto* dynamic = rendering ? geometry.AsDynamicTriShape() : nullptr;
			if ((!dynamic && (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride < 16)) || !stride || stride > 256 ||
				!count || !indexCount || count > 65535 || out.vertices.size() + count > kMaxVertices ||
				out.indices.size() + indexCount > kMaxIndices)
				return false;
			const auto transform = Rows(geometry.world);
			if (!Finite(transform))
				return false;
			const bool deferDecode = deferred && rendering && actorMaterial;
			std::vector<uint8_t> deformed;
			if (dynamic) {
				deformed.resize(count * 16u);
				auto& data = dynamic->GetDynamicTrishapeRuntimeData();
				RE::BSSpinLockGuard lock(data.lock);
				if (!data.dynamicData || data.dataSize < count * 16u)
					return false;
				std::memcpy(deformed.data(), data.dynamicData, deformed.size());
			}
			const auto* raw = runtime.rendererData->rawVertexData;
			const auto* triangles = runtime.rendererData->rawIndexData + slice->first;
			const auto base = uint32_t(out.vertices.size());
			const auto firstPrimitive = uint32_t(out.indices.size() / 3);
			if (deferDecode) {
				deferred->packedPositions = std::move(deformed);
				deferred->packedVertices.assign(raw, raw + count * stride);
				deferred->rigidIndices.assign(triangles, triangles + indexCount);
				deferred->rigidBound = geometry.worldBound;
				deferred->layout = NativeGeometry::CaptureLayout(desc);
				deferred->stride = stride;
			} else if (!DecodeRigidStream(out, captureBounds, transform, geometry.worldBound, dynamic ? deformed.data() : raw,
				dynamic ? 16u : stride, count, triangles, indexCount)) {
				return false;
			}
			if (rendering) {
				CharacterPart part;
				part.objectIdentity = reinterpret_cast<uintptr_t>(&geometry);
				part.nameIdentity = reinterpret_cast<uintptr_t>(geometry.name.c_str());
				part.sourceVertices = reinterpret_cast<uintptr_t>(runtime.rendererData->rawVertexData);
				part.sourcePose = transform;
				part.firstPrimitive = firstPrimitive;
				part.primitiveCount = uint32_t(indexCount / 3);
				part.firstVertex = base;
				part.vertexCount = uint32_t(count);
				if (!deferDecode)
					part.attributes = NativeGeometry::DecodeAttributes(raw, uint32_t(count), stride, NativeGeometry::CaptureLayout(desc),
						dynamic ? deformed.data() : nullptr);
				CaptureRenderingMaterial(part, runtime.shaderProperty.get(),
					runtime.alphaProperty.get(), desc, skinTextures, actorMaterial,
					&geometry,
					deferDecode ? deferred->CoverageFlags() : 0u);
				if (deferDecode)
					deferred->renderingPart.emplace(std::move(part));
				else
					out.partRecords.push_back(std::move(part));
			} else if (illumination) {
				out.illumination = DX12::CaptureIlluminationSource(runtime.shaderProperty.get(), desc).Decode({ raw, count * stride }, stride, true);
			}
			return true;
		}

		static bool CapturePart(RE::BSGeometry* geometry, Snapshot& out, bool mover, SkinPartInput* deferred, bool rendering, bool illumination, RE::BSTextureSet* skinTextures)
		{
			if (!geometry)
				return false;
			const auto& runtime = geometry->GetGeometryRuntimeData();
			const auto participation = ClassifyGeometryWithRuntime(*geometry, runtime, rendering && !mover, !mover, UINT32_MAX, false, rendering);
			if (!participation || (!mover && (!participation.receiver || !participation.caster)))
				return false;
			const auto* property = runtime.shaderProperty.get();
			if (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim))
				return false;
			if (!runtime.skinInstance)
				return (rendering || !geometry->AsDynamicTriShape()) && CaptureRigid(*geometry, out, !mover, rendering, illumination, skinTextures, !mover, deferred);
			const auto* skin = runtime.skinInstance.get();
			const auto* partitions = skin->skinPartition.get();
			auto* skinData = skin->skinData.get();
			const auto authoredBoneCount = skinData ? skinData->GetBoneCount() : 0u;
			if (!partitions || !skinData || !skin->bones || !authoredBoneCount ||
				!skinData->GetBoneDataAddress(0) || !partitions->numPartitions ||
				partitions->numPartitions > kMaxPartitions || partitions->partitions.size() < partitions->numPartitions)
				return false;
			const uint32_t boneCount = std::min<uint32_t>(uint32_t(authoredBoneCount), 256u);
			if (out.bones.size() + boneCount > kMaxBones)
				return false;

			const size_t count = partitions->vertexCount;
			if (!count || count > 65535 || out.vertices.size() + count > kMaxVertices)
				return false;
			const RE::NiSkinPartition::Partition* stream = nullptr;
			for (uint32_t i = 0; i < partitions->numPartitions; ++i) {
				const auto& part = partitions->partitions[i];
				auto desc = part.vertexDesc;
				const auto stride = desc.GetSize();
				const auto offset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING);
				if (part.buffData && part.buffData->rawVertexData &&
					desc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED) &&
					stride >= 12 && stride <= 256 && offset <= stride - 12) {
					stream = &part;
					break;
				}
			}
			if (!stream)
				return false;
			auto desc = stream->vertexDesc;
			const auto stride = desc.GetSize();
			const auto offset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING);
			const auto* raw = stream->buffData->rawVertexData;
			SkinPartInput captured;
			const bool deferDecode = rendering && deferred && !mover;
			std::vector<std::array<float, 3>> dynamicPositions;
			if (auto* dynamic = geometry->AsDynamicTriShape()) {
				auto& data = dynamic->GetDynamicTrishapeRuntimeData();
				RE::BSSpinLockGuard lock(data.lock);
				if (!data.dynamicData || data.dataSize < count * 16u)
					return false;
				const auto* positions = static_cast<const uint8_t*>(data.dynamicData);
				if (deferDecode)
					captured.packedPositions.assign(positions, positions + count * 16u);
				else {
					dynamicPositions.resize(count);
					for (size_t i = 0; i < count; ++i)
						std::memcpy(dynamicPositions[i].data(), positions + i * 16u, sizeof(dynamicPositions[i]));
				}
			} else if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || offset < 16 || stride < 28) {
				return false;
			}

			std::vector<Bone> bones(boneCount);
			std::vector<bool> validBones(boneCount, false);
			for (uint32_t i = 0; i < boneCount; ++i) {
				if (!skin->bones[i])
					continue;
				const auto transform = skin->bones[i]->world * skinData->GetBoneDataSkinToBone(i);
				bones[i] = Rows(transform);
				validBones[i] = Finite(bones[i]);
			}
			captured.geometry = reinterpret_cast<uintptr_t>(geometry);
			if (rendering) {
				auto& part = captured.renderingPart.emplace();
				part.objectIdentity = captured.geometry;
				part.nameIdentity = reinterpret_cast<uintptr_t>(geometry->name.c_str());
				part.sourceVertices = reinterpret_cast<uintptr_t>(raw);
				// Animated upload buffers can rotate. The attached skin instance
				// plus independently verified local topology identifies the rig.
				part.skinBinding = reinterpret_cast<uintptr_t>(skin);
				part.sourcePose = Rows(geometry->world);
				part.bindPose = true;
				part.vertexCount = uint32_t(count);
				captured.layout = NativeGeometry::CaptureLayout(desc);
				uint32_t flags = 0;
				if (deferDecode) {
					captured.stride = stride;
					captured.influenceOffset = offset;
					captured.packedVertices.assign(raw, raw + count * stride);
					flags = captured.CoverageFlags();
				} else {
					part.attributes = NativeGeometry::DecodeAttributes(raw, uint32_t(count), stride, captured.layout);
				}
				CaptureRenderingMaterial(part, property, runtime.alphaProperty.get(), desc, skinTextures, !mover,
					geometry, flags);
			} else if (illumination) {
				captured.illumination = std::make_unique<DX12::IlluminationSource>(DX12::CaptureIlluminationSource(property, desc));
				if (captured.illumination->uvOffset <= stride - sizeof(uint32_t))
					captured.packedVertices.resize(count * sizeof(uint32_t));
			}
			captured.bones = std::move(bones);
			captured.validBones = std::move(validBones);
			if (!deferDecode) {
				const bool interleaved = dynamicPositions.empty();
				if (interleaved)
					captured.positions.resize(count);
				else
					captured.positions = std::move(dynamicPositions);
				captured.influences.resize(count);
				auto* packedUVs = captured.packedVertices.empty() ? nullptr : captured.packedVertices.data();
				for (size_t i = 0; i < count; ++i) {
					const auto* vertex = raw + i * stride;
					if (interleaved)
						std::memcpy(captured.positions[i].data(), vertex, sizeof(captured.positions[i]));
					std::memcpy(captured.influences[i].data(), vertex + offset, captured.influences[i].size());
					if (packedUVs)
						std::memcpy(packedUVs + i * sizeof(uint32_t), vertex + captured.illumination->uvOffset, sizeof(uint32_t));
				}
			}
			size_t capturedIndices = 0;
			captured.partitions.resize(partitions->numPartitions);
			for (uint32_t i = 0; i < partitions->numPartitions; ++i) {
				const auto& part = partitions->partitions[i];
				if (!part.triangles || part.strips)
					continue;
				const auto* triangles = part.triList ? part.triList :
				                                       (part.buffData ? part.buffData->rawIndexData : nullptr);
				const size_t indexCount = size_t(part.triangles) * 3u;
				if (triangles && indexCount <= kMaxIndices - capturedIndices) {
					captured.partitions[i].assign(triangles, triangles + indexCount);
					if (deferDecode)
						capturedIndices += indexCount;
				}
			}
			if (deferred) {
				*deferred = std::move(captured);
				return true;
			}
			return DecodeSkinPart(captured, out, mover, nullptr);
		}

		static bool DecodeSkinPart(SkinPartInput& input, Snapshot& out, bool mover, InfluenceCache* cache)
		{
			const auto count = input.positions.size();
			const uint32_t boneCount = uint32_t(input.bones.size());
			if (out.bones.size() + boneCount > kMaxBones || out.vertices.size() + count > kMaxVertices)
				return false;
			const uint32_t boneBase = uint32_t(out.bones.size()), vertexBase = uint32_t(out.vertices.size());
			auto* cached = cache ? cache->Prepare(out.parts, input.geometry, count, input.validBones) : nullptr;
			const size_t indexBase = out.indices.size();
			const auto publishPart = [&] {
				if (input.illumination) {
					input.illumination->uvOffset = 0;
					auto capture = input.illumination->Decode(input.packedVertices, sizeof(uint32_t), true);
					out.AppendIllumination(std::move(*capture), indexBase, vertexBase, uint32_t(count));
				}
				if (!input.renderingPart)
					return;
				auto part = std::move(*input.renderingPart);
				part.firstPrimitive = uint32_t(indexBase / 3);
				part.primitiveCount = uint32_t((out.indices.size() - indexBase) / 3);
				part.firstVertex = vertexBase;
				out.partRecords.push_back(std::move(part));
			};
			const auto samePartitions = [&] {
				if (!cached || cached->partitions.size() != input.partitions.size())
					return false;
				for (size_t i = 0; i < input.partitions.size(); ++i)
					if (!cached->partitions[i].Matches(input.partitions[i]))
						return false;
				return true;
			};
			if (cached && !cached->decodedIndices.empty() && cached->decodedVertexBase == vertexBase &&
				cached->decodedBoneBase == boneBase && cached->decodedIndexBase == indexBase &&
				cached->decodedPositions == input.positions && cached->decodedInfluences == input.influences && samePartitions()) {
				out.vertices.insert(out.vertices.end(), cached->decodedVertices.begin(), cached->decodedVertices.end());
				out.bones.insert(out.bones.end(), input.bones.begin(), input.bones.end());
				out.indices.insert(out.indices.end(), cached->decodedIndices.begin(), cached->decodedIndices.end());
				if (!mover)
					out.boundParts.push_back({ vertexBase, uint32_t(count), boneBase, boneCount, cached->validVertices,
						std::move(input.validBones), cached->decodedBounds, true });
				publishPart();
				++out.parts;
				++out.reusedTopology;
				return true;
			}
			CasterBounds localBounds;
			std::vector<Vertex> vertices(count);
			std::vector<bool> validVertices(count, false);
			for (size_t i = 0; i < count; ++i) {
				auto& vertex = vertices[i];
				vertex.position = input.positions[i];
				if (!Finite(vertex.position))
					continue;
				CachedInfluence temporary;
				auto& influence = cached ? cached->vertices[i] : temporary;
				const auto& packed = input.influences[i];
				if (!influence.initialized || influence.packed != packed)
					DecodeInfluence(influence, packed.data(), input.validBones);
				vertex.weights = influence.weights;
				for (size_t lane = 0; lane < vertex.weights.size(); ++lane)
					if (influence.acceptedLanes & (1u << lane))
						vertex.bones[lane] = boneBase + influence.bones[lane];
				if (influence.valid) {
					validVertices[i] = true;
					localBounds.IncludePoint(vertex.position);
				}
			}

			if (cached)
				cache->PrepareTopology(*cached, uint32_t(input.partitions.size()), validVertices);
			std::vector<uint32_t> indices;
			for (uint32_t i = 0; i < input.partitions.size(); ++i) {
				const std::span<const uint16_t> source(input.partitions[i]);
				if (source.empty() || out.indices.size() + indices.size() + source.size() > kMaxIndices)
					continue;
				auto* partition = cached && i < cached->partitions.size() ? &cached->partitions[i] : nullptr;
				if (partition && partition->Matches(source)) {
					for (const auto index : partition->validated)
						indices.push_back(vertexBase + index);
				} else {
					auto validated = ValidateCharacterTriangles(source, validVertices);
					if (partition)
						cache->Remember(*cached, i, source, validated);
					for (const auto index : validated)
						indices.push_back(vertexBase + index);
				}
			}
			if (indices.empty())
				return false;
			out.vertices.insert(out.vertices.end(), vertices.begin(), vertices.end());
			out.bones.insert(out.bones.end(), input.bones.begin(), input.bones.end());
			if (!mover)
				out.boundParts.push_back({ vertexBase, uint32_t(count), boneBase, boneCount, std::move(validVertices),
					std::move(input.validBones), localBounds, true });
			out.indices.insert(out.indices.end(), indices.begin(), indices.end());
			if (cached && samePartitions()) {
				cached->decodedVertexBase = vertexBase;
				cached->decodedBoneBase = boneBase;
				cached->decodedIndexBase = indexBase;
				cached->decodedBounds = localBounds;
				cached->decodedPositions = std::move(input.positions);
				cached->decodedInfluences = std::move(input.influences);
				cached->decodedVertices = std::move(vertices);
				cached->decodedIndices = std::move(indices);
			} else if (cached) {
				cached->ClearDecoded();
			}
			publishPart();
			++out.parts;
			return true;
		}

		static bool AppendRigidPart(Snapshot& part, Snapshot& out)
		{
			if (part.parts != 1 || out.vertices.size() + part.vertices.size() > kMaxVertices ||
				out.bones.size() + part.bones.size() > kMaxBones || out.indices.size() + part.indices.size() > kMaxIndices)
				return false;
			const uint32_t vertexBase = uint32_t(out.vertices.size()), boneBase = uint32_t(out.bones.size());
			for (auto& vertex : part.vertices)
				for (auto& bone : vertex.bones)
					bone += boneBase;
			for (auto& index : part.indices)
				index += vertexBase;
			for (auto& bounds : part.boundParts) {
				bounds.firstVertex += vertexBase;
				bounds.firstBone += boneBase;
				out.boundParts.push_back(std::move(bounds));
			}
			out.vertices.insert(out.vertices.end(), part.vertices.begin(), part.vertices.end());
			out.bones.insert(out.bones.end(), part.bones.begin(), part.bones.end());
			if (part.illumination)
				out.AppendIllumination(std::move(*part.illumination), out.indices.size(), vertexBase, uint32_t(part.vertices.size()));
			for (auto& metadata : part.partRecords) {
				metadata.firstVertex += vertexBase;
				metadata.firstPrimitive += uint32_t(out.indices.size() / 3);
				out.partRecords.push_back(std::move(metadata));
			}
			out.indices.insert(out.indices.end(), part.indices.begin(), part.indices.end());
			++out.parts;
			return true;
		}

		static void DecodeActorPart(ActorPartInput& part, Snapshot& out, InfluenceCache& cache)
		{
			if (out.parts >= kMaxParts || out.vertices.size() >= kMaxVertices)
				return;
			if (part.valid && !part.skin.rigidIndices.empty()) {
				auto& stream = part.skin;
				auto& metadata = *stream.renderingPart;
				metadata.firstVertex = uint32_t(out.vertices.size());
				metadata.firstPrimitive = uint32_t(out.indices.size() / 3);
				const bool dynamic = !stream.packedPositions.empty();
				if (!DecodeRigidStream(out, true, metadata.sourcePose, stream.rigidBound,
						dynamic ? stream.packedPositions.data() : stream.packedVertices.data(),
						dynamic ? 16u : stream.stride, metadata.vertexCount, stream.rigidIndices.data(), stream.rigidIndices.size())) {
					++out.rejected;
					return;
				}
				metadata.attributes = NativeGeometry::DecodeAttributes(stream.packedVertices.data(), metadata.vertexCount,
					stream.stride, stream.layout, dynamic ? stream.packedPositions.data() : nullptr);
				out.partRecords.push_back(std::move(metadata));
				return;
			}
			if (part.valid)
				part.skin.Unpack();
			if (!part.valid || (!part.skin.positions.empty() ?
									   !DecodeSkinPart(part.skin, out, false, &cache) :
									   !AppendRigidPart(part.rigid, out)))
				++out.rejected;
		}

		static void DecodeActorParts(ActorInput& input, InfluenceCache& cache)
		{
			ZoneScopedN("DX12::Characters::DecodeParts");
			for (auto& part : input.pendingParts)
				DecodeActorPart(part, input.snapshot, cache);
			input.pendingParts.clear();
		}

		struct ActorCloneOwnership
		{
			std::unordered_map<const RE::NiAVObject*, RE::BSTextureSet*> equipped;
			std::unordered_set<const RE::NiAVObject*> buffered;
			std::unordered_map<const RE::NiAVObject*, uint32_t> slots;
			std::array<bool, RE::BIPED_OBJECTS::kCrossbow + 1> weapons{};

			explicit ActorCloneOwnership(RE::Actor& actor, const RE::NiAVObject* root, bool rendering, bool viewModel)
			{
				if (!rendering)
					return;
				const auto& biped = actor.GetBiped(viewModel);
				if (!biped)
					return;
				const auto* npc = actor.GetActorBase();
				const auto sex = npc ? uint32_t(npc->GetSex()) : UINT32_MAX;
				uint32_t slot = 0;
				for (const auto& part : biped->objects) {
					const auto index = slot++;
					if (part.item && part.partClone && part.partClone.get() != root) {
						slots.try_emplace(part.partClone.get(), index);
						// Same equipped slot domain as Util::ForEachHeldWeaponGeometry.
						if (index >= RE::BIPED_OBJECTS::kOneHandSword && index <= RE::BIPED_OBJECTS::kCrossbow)
							weapons[index] = part.item->IsWeapon();
						auto* skin = part.skinTexture;
						if (!skin && part.addon && sex < std::size(part.addon->skinTextures))
							skin = part.addon->skinTextures[sex];
						const auto [it, inserted] = equipped.try_emplace(part.partClone.get(), skin);
						if (!inserted && !it->second)
							it->second = skin;
					}
				}
				for (const auto& part : biped->bufferedObjects)
					if (part.partClone && part.partClone.get() != root && !equipped.contains(part.partClone.get()))
						buffered.insert(part.partClone.get());
			}

			bool Resolve(RE::BSGeometry& geometry, const RE::NiAVObject* root, bool& activeClone, RE::BSTextureSet*& skinTextures, uint32_t* slot = nullptr) const
			{
				const RE::NiAVObject* child = nullptr;
				auto* node = static_cast<RE::NiAVObject*>(&geometry);
				uint32_t depth = 0;
				for (; node && node != root && depth < NativeGeometry::kSceneOwnerDepth; ++depth, child = node, node = node->parent) {
					if (node->GetAppCulled())
						return false;
					if (child) {
						if (auto* parent = node->AsNode(); parent && parent->AsSwitchNode()) {
							const auto active = parent->AsSwitchNode()->GetSwitchRuntimeData().index;
							const auto& children = parent->GetChildren();
							if (active < 0 || size_t(active) >= children.free_idx() || children[uint16_t(active)].get() != child)
								return false;
						}
					}
					if (!activeClone) {
						if (const auto found = equipped.find(node); found != equipped.end()) {
							activeClone = true;
							if (slot)
								*slot = slots.at(node);
							skinTextures = found->second;
						} else if (buffered.contains(node)) {
							return false;
						}
					}
				}
				return node == root;
			}
		};

		static bool InViewModelCamera()
		{
			auto* camera = globals::game::playerCamera;
			return !globals::game::isVR && camera && camera->currentState &&
				camera->currentState == camera->GetRuntimeData().cameraStates[RE::CameraStates::kFirstPerson];
		}

		// Project the first-person rig into the world camera's frustum, preserving
		// depth and its previous posed stream. Engine access stays on the capture thread.
		static Bone ViewModelProjection()
		{
			Bone out{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
			auto* camera = globals::game::playerCamera;
			if (!camera || !camera->cameraRoot)
				return out;
			const auto& lens = camera->GetRuntimeData2();
			const float scale = [](const auto& data) {
				if constexpr (requires { data.firstPersonFOV; }) {
					if (data.worldFOV > 1.f && data.worldFOV < 179.f && data.firstPersonFOV > 1.f && data.firstPersonFOV < 179.f) {
						constexpr float radians = 0.00872664626f;
						return std::tan(float(data.worldFOV) * radians) / std::tan(float(data.firstPersonFOV) * radians);
					}
				}
				return 1.f;
			}(lens);
			if (scale == 1.f)
				return out;
			const auto& cameraPose = camera->cameraRoot->world;
			const auto& rotation = cameraPose.rotate.entry;
			const auto position = std::array{ cameraPose.translate.x, cameraPose.translate.y, cameraPose.translate.z };
			for (size_t r = 0; r < 3; ++r) {
				out[r * 4 + 3] = position[r];
				for (size_t c = 0; c < 3; ++c) {
					const float component = (r == c ? scale : 0.f) + (1.f - scale) * rotation[r][1] * rotation[c][1];
					out[r * 4 + c] = component;
					out[r * 4 + 3] -= component * position[c];
				}
			}
			return out;
		}

		static void ApplyViewModelProjection(Snapshot& snapshot, const Bone& projection)
		{
			if (!Finite(projection))
				return;
			for (auto& matrix : snapshot.bones) {
				const auto original = matrix;
				for (size_t r = 0; r < 3; ++r)
					for (size_t c = 0; c < 4; ++c)
						matrix[r*4+c] = projection[r*4] * original[c] + projection[r*4+1] * original[4+c] +
							projection[r*4+2] * original[8+c] + (c == 3 ? projection[r*4+3] : 0.f);
			}
		}

		static void Capture(bool playerOnly, InfluenceCache& cache, ActorInput& input, bool rendering, bool illumination)
		{
			ZoneScopedN("DX12::Characters::EngineCapture");
			auto& result = input.snapshot;
			// Full Native can stage packed positions in addition to the interleaved
			// skin stream. Never flush this queue by decoding on the capture thread.
			const size_t kStagingBytes = size_t(kMaxVertices) * (rendering ? 80u : sizeof(Vertex)) +
			                             size_t(kMaxIndices) * sizeof(uint32_t) + size_t(kMaxBones) * sizeof(Bone);
			size_t stagedBytes = 0;
			uint32_t actors = 0, staleCloneParts = 0;
			auto* player = globals::game::player;
			const auto needsMore = [&] {
				return result.parts < kMaxParts && result.vertices.size() < kMaxVertices &&
				       (!rendering || input.pendingParts.size() < 2u * kMaxParts);
			};
			std::unordered_set<const RE::BSGeometry*> visited;
			const auto captureActor = [&](RE::Actor* actor) {
				if (!actor || actors >= kMaxActors || !needsMore() || !actor->Is3DLoaded())
					return;
				RE::NiPointer<RE::NiAVObject> root{ actor->Get3D(input.viewModel) };
				if (!root)
					return;
				++actors;
				const ActorCloneOwnership ownership(*actor, root.get(), rendering, input.viewModel);
				Util::ForEachGeometryWhile(root.get(), [&](RE::BSGeometry* geometry) {
					if (!rendering) {
						for (auto* node = geometry->parent; node; node = node->parent) {
							if (node->GetAppCulled())
								return true;
						}
					}
					if (!rendering && input.pendingParts.size() >= kMaxParts) {
						DecodeActorParts(input, cache);
						stagedBytes = 0;
					}
					if (!needsMore())
						return false;
					RE::BSTextureSet* skinTextures = nullptr;
					bool activeClone = false;
					uint32_t equipmentSlot = UINT32_MAX;
					if (rendering) {
						if (!geometry || !ownership.Resolve(*geometry, root.get(), activeClone, skinTextures, &equipmentSlot) ||
							!visited.insert(geometry).second) {
							++staleCloneParts;
							return needsMore();
						}
					}
					ActorPartInput part;
					part.valid = CapturePart(geometry, part.rigid, false, &part.skin, rendering, illumination, skinTextures);
					if (rendering && !part.valid) {
						++result.rejected;
						return needsMore();
					}
					auto* metadata = part.skin.renderingPart ? &*part.skin.renderingPart :
						(part.rigid.partRecords.size() == 1 ? &part.rigid.partRecords.front() : nullptr);
					if (metadata) {
						metadata->activeEquipment = activeClone;
						metadata->equipmentSlot = equipmentSlot;
						metadata->actorIdentity = actor->GetFormID();
						metadata->heldWeapon = equipmentSlot < ownership.weapons.size() && ownership.weapons[equipmentSlot];
					}
					// Resolve engine state before handing the immutable snapshot to the worker.
					if (part.valid && metadata && metadata->material.fur && !metadata->material.translucency &&
						!metadata->material.blendCode && ((metadata->attributes && (metadata->attributes->flags & NativeGeometry::kGeometryHasUV)) ||
							(!part.skin.packedVertices.empty() && (part.skin.CoverageFlags() & NativeGeometry::kGeometryHasUV)))) {
						const auto& fur = *metadata->material.fur;
						metadata->furMotion = globals::features::furShells.CaptureNativeMotion(geometry,
							fur.shape[0], fur.shape[1], fur.fade[0], fur.fade[1], fur.color[2], fur.color[3]);
					}
					const auto bytes = part.Bytes();
					if (bytes > kStagingBytes - stagedBytes) {
						if (rendering) {
							++result.rejected;
							return needsMore();
						}
						DecodeActorParts(input, cache);
						stagedBytes = 0;
					}
					if (bytes > kStagingBytes) {
						DecodeActorPart(part, result, cache);
						return needsMore();
					}
					if (needsMore()) {
						stagedBytes += bytes;
						input.pendingParts.push_back(std::move(part));
					}
					return needsMore();
				});
			};
			if (playerOnly) {
				ZoneScopedN("DX12::Characters::PlayerCapture");
				captureActor(player);
				TracyPlot("DX12.Characters.PlayerActorsCaptured", int64_t(actors));
				TracyPlot("DX12.Characters.PlayerStaleCloneParts", int64_t(staleCloneParts));
			} else {
				ZoneScopedN("DX12::Characters::NPCCapture");
				Util::ForEachLoadedActorWhile([&](RE::Actor* actor) {
					if (actor != player)
						captureActor(actor);
					return actors < kMaxActors && needsMore();
				});
				TracyPlot("DX12.Characters.NPCActorsCaptured", int64_t(actors));
				TracyPlot("DX12.Characters.NPCStaleCloneParts", int64_t(staleCloneParts));
			}
			input.observedActors = actors;
			TracyPlot("DX12.Characters.StagedBytes", int64_t(stagedBytes));
		}

	public:
		static SkinningPipeline CreateSkinning(ID3D12Device* device, bool native)
		{
			CD3DX12_ROOT_PARAMETER params[6];
			params[0].InitAsShaderResourceView(0);
			params[1].InitAsShaderResourceView(1);
			params[2].InitAsUnorderedAccessView(0);
			params[3].InitAsConstants(1, 0);
			if (native) {
				params[4].InitAsShaderResourceView(2);
				params[5].InitAsUnorderedAccessView(1);
			}
			const CD3DX12_ROOT_SIGNATURE_DESC desc(native ? 6u : 4u, params);
			winrt::com_ptr<ID3DBlob> blob, errors;
			SkinningPipeline result;
			DX::ThrowIfFailed(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
			DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(result.root.put())));
			result.root->SetName(L"NativeLLF::CharacterRoot");
			if (native) {
				result.state = LoadNativeCompute(device, result.root.get(), PipelineFingerprint(blob->GetBufferPointer(), blob->GetBufferSize()),
					"CharacterSkinningNative.dxil", 16 * VideoMemoryBudget::kMiB);
			} else {
				const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" /
					"CharacterSkinning.dxil", 16 * VideoMemoryBudget::kMiB);
				D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
				pso.pRootSignature = result.root.get();
				pso.CS = { shader.data(), shader.size() };
				DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(result.state.put())));
			}
			result.state->SetName(L"NativeLLF::CharacterPipeline");
			return result;
		}

	private:
		bool Initialize(const GraphicsBackend& backend)
		{
			auto* device = backend.d3d12Device.get();
			if (pipeline && (owner.d3d12Device.get() != device || owner.commandQueue.get() != backend.commandQueue.get()))
				throw std::runtime_error("Character caster device changed");
			// Mover submission may overlap a pose still recording with this pair.
			// Acquire a new shader generation only between actor jobs.
			if (pipeline && (!renderingMetadata || pendingActors))
				return true;
			auto program = renderingMetadata ? AcquireNativeSkinning(device) : CreateSkinning(device, false);
			if (!program.state)
				return false;
			if (pipeline) {
				// In-flight poses retain the previous revision with their own fence.
				if (pipeline.get() != program.state.get()) {
					root = std::move(program.root);
					pipeline = std::move(program.state);
				}
				return true;
			}
			winrt::com_ptr<ID3D12Fence> newFence, newMoverFence;
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newFence.put())));
			newFence->SetName(L"NativeLLF::CharacterFence");
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newMoverFence.put())));
			newMoverFence->SetName(L"NativeLLF::RigidMoverFence");
			owner = backend;
			root = std::move(program.root);
			pipeline = std::move(program.state);
			completion = std::move(newFence);
			moverCompletion = std::move(newMoverFence);
			return true;
		}

	public:
		explicit NativeCharacterCasters(bool rendering = false, bool illumination = false) :
			renderingMetadata(rendering), illuminationMetadata(illumination) {}

		/** @brief Cancels pending actor work and retires GPU resources. */
		~NativeCharacterCasters()
		{
			if (pendingMovers)
				pendingMovers->canceled.store(true, std::memory_order_release);
			CancelActorWork();
			combined.reset();
			for (auto& actor : actorFrames)
				actor.reset();
			for (auto& slot : moverSlots)
				if (slot && !GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					const auto value = slot->readyValue;
					RetireAfterFences(std::move(slot), owner.d3d12Device, { FencePoint(moverCompletion.get(), value) });
				}
			for (auto& group : actorSlots)
				for (auto& slot : group)
					if (slot && !GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
						const auto value = slot->readyValue;
						RetireAfterFences(std::move(slot), owner.d3d12Device, { FencePoint(completion.get(), value) });
					}
		}

		/** @brief Captures or updates one observed rigid mover for the current frame. */
		void ObserveRigidMover(RE::BSGeometry& geometry, uint32_t frame, uint32_t scope, bool observed = true,
			const GeometryParticipation* observedParticipation = nullptr, bool knownLiveOwner = false)
		{
			BeginMoverFrame(frame, scope);
			const auto participation = observedParticipation ? *observedParticipation : ClassifyGeometry(geometry, renderingMetadata && bool(geometry.GetGeometryRuntimeData().alphaProperty), false, frame, renderingMetadata);
			if (!participation) {
				ExcludeRigidMover(geometry, frame, scope);
				return;
			}
			const uint32_t mask = (participation.receiver ? kDynamicReceiver : 0u) | (participation.caster ? kDynamicCaster : 0u);
			const bool alreadySeen = seenMovers.contains(&geometry);
			if (movers.size() >= MoverCapacity() && !alreadySeen)
				return;
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if (!tri || (!renderingMetadata && geometry.AsDynamicTriShape()) || runtime.skinInstance || (!renderingMetadata && runtime.alphaProperty) ||
				!runtime.rendererData || !runtime.rendererData->rawVertexData || !runtime.rendererData->rawIndexData)
				return;
			const auto counts = tri->GetTrishapeRuntimeData();
			const auto slice = RigidIndexSlice(geometry, counts.triangleCount, renderingMetadata);
			if (!slice)
				return;
			auto desc = runtime.vertexDesc;
			const MeshKey key{ reinterpret_cast<uintptr_t>(&geometry), reinterpret_cast<uintptr_t>(runtime.rendererData->rawVertexData),
				reinterpret_cast<uintptr_t>(runtime.rendererData->rawIndexData),
				uintptr_t(counts.vertexCount), uintptr_t(counts.triangleCount), uintptr_t(desc.GetSize()),
				(renderingMetadata || illuminationMetadata) && runtime.shaderProperty ? reinterpret_cast<uintptr_t>(runtime.shaderProperty->material) : 0,
				renderingMetadata ? reinterpret_cast<uintptr_t>(runtime.alphaProperty.get()) : 0, uintptr_t(slice->first), uintptr_t(slice->second) };
			auto transform = Rows(geometry.world);
			if (!Finite(transform))
				return;
			auto found = moverMeshes.find(key);
			const bool refreshPositions = renderingMetadata && geometry.AsDynamicTriShape() &&
				found != moverMeshes.end() && found->second->lastFrame != frame;
			if (found == moverMeshes.end() || refreshPositions) {
				if (!observed || (found == moverMeshes.end() && moverMeshes.size() >= MoverCapacity()) || newMoverMeshes >= NewMoverLimit())
					return;
				Snapshot snapshot;
				const auto* property = runtime.shaderProperty.get();
				if (!property || property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim) ||
					!CaptureRigid(geometry, snapshot, false, renderingMetadata, illuminationMetadata) || snapshot.parts != 1)
					return;
				auto mesh = std::make_shared<RigidMesh>();
				mesh->geometry = RE::NiPointer<RE::BSGeometry>(&geometry);
				mesh->buffers->positions.reserve(snapshot.vertices.size());
				for (const auto& vertex : snapshot.vertices) {
					mesh->buffers->positions.push_back(vertex.position);
					mesh->buffers->localBounds.IncludePoint(vertex.position);
				}
				mesh->buffers->indices = std::move(snapshot.indices);
				mesh->buffers->illumination = std::move(snapshot.illumination);
				if (renderingMetadata && geometry.AsDynamicTriShape()) {
					uint64_t hash = 14695981039346656037ull;
					for (const auto index : mesh->buffers->indices)
						hash = (hash ^ index) * 1099511628211ull;
					mesh->buffers->deformationTopology = hash;
				}
				mesh->buffers->triangleCount = uint32_t(mesh->buffers->indices.size() / 3);
				if (renderingMetadata)
					mesh->partRecords = std::make_shared<const std::vector<CharacterPart>>(std::move(snapshot.partRecords));
				found = moverMeshes.insert_or_assign(key, std::move(mesh)).first;
				++newMoverMeshes;
			}
			auto& mesh = *found->second;
			if (renderingMetadata && observed && mesh.lastFrame != frame && mesh.partRecords && !mesh.partRecords->empty() &&
				(runtime.alphaProperty || mesh.partRecords->front().alphaTest || mesh.partRecords->front().material.translucency != 0u)) {
				const auto& old = mesh.partRecords->front();
				CharacterPart updated;
				updated.attributes = old.attributes;
				CaptureRenderingMaterial(updated, runtime.shaderProperty.get(), runtime.alphaProperty.get(), desc, nullptr, false, &geometry);
				if (updated.material.identity != old.material.identity || updated.alphaThreshold != old.alphaThreshold ||
					updated.alphaComparison != old.alphaComparison || updated.alphaTest != old.alphaTest ||
					updated.vertexAlpha != old.vertexAlpha || updated.materialAlpha != old.materialAlpha) {
					auto edited = std::make_shared<std::vector<CharacterPart>>(*mesh.partRecords);
					auto& part = edited->front();
					part.material = std::move(updated.material);
					part.alphaThreshold = updated.alphaThreshold;
					part.alphaComparison = updated.alphaComparison;
					part.alphaTest = updated.alphaTest;
					part.vertexAlpha = updated.vertexAlpha;
					part.materialAlpha = updated.materialAlpha;
					mesh.partRecords = std::move(edited);
					++moverRevision;
				}
			}
			if (observed) {
				mesh.refreshableOwner = knownLiveOwner && !geometry.AsDynamicTriShape();
				mesh.lastFrame = frame;
				mesh.lastOwnerValidation = frame;
				mesh.ownerEpoch = DX12::WorkloadBudget().ObservationEpoch();
				mesh.parentIdentity = reinterpret_cast<uintptr_t>(geometry.parent);
				mesh.lastObservedTransform = transform;
				mesh.lastObservedMask = mask;
			}
			const auto& position = geometry.world.translate;
			const float dx = position.x - moverPlayerPosition[0], dy = position.y - moverPlayerPosition[1], dz = position.z - moverPlayerPosition[2];
			const auto interval = moverPlayerValid ? DX12::MoverUpdateInterval(DX12::WorkloadBudget().Stage(), dx * dx + dy * dy + dz * dz) : 1u;
			bool significant = !mesh.hasTransform || mesh.lastMask != mask;
			float displacement = 0.0f;
			for (size_t i = 0; i < transform.size(); ++i) {
				const float delta = transform[i] - mesh.lastTransform[i];
				if (i % 4 == 3)
					displacement += delta * delta;
				else if (std::abs(delta) > 0.05f)
					significant = true;
			}
			significant |= displacement >= DX12::kSignificantMoverUnits * DX12::kSignificantMoverUnits;
			if (!renderingMetadata && !significant && !DX12::UpdateDue(frame, key[0], interval, mesh.lastTransformFrame)) {
				transform = mesh.lastTransform;
				if (mesh.lastSkipFrame != frame) {
					mesh.lastSkipFrame = frame;
					DX12::WorkloadBudget().RecordSkippedMover();
				}
			} else {
				mesh.lastTransform = transform;
				mesh.lastMask = mask;
				mesh.lastTransformFrame = frame;
				mesh.hasTransform = true;
			}
			const auto existing = alreadySeen ?
				std::ranges::find_if(movers, [&](const auto& mover) { return mover.mesh->geometry.get() == &geometry; }) : movers.end();
			if (existing != movers.end()) {
				if (existing->mesh != found->second || existing->transform != transform || existing->mask != mask) {
					*existing = { found->second, transform, mask };
					++moverRevision;
				}
				return;
			}
			seenMovers.insert(&geometry);
			movers.push_back({ found->second, transform, mask });
			++moverRevision;
		}

		/** @brief Reports whether a mover already validated this frame can skip observation. */
		bool SkipRepeatedMoverObservation(RE::BSGeometry& geometry, uint32_t frame, uint32_t scope,
			const GeometryParticipation& participation)
		{
			if ((!renderingMetadata && (DX12::WorkloadBudget().Stage() < 6 || !moverPlayerValid)) || moverScope != scope || moverFrame != frame)
				return false;
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if (!tri || !runtime.rendererData || runtime.skinInstance || (!renderingMetadata && (runtime.alphaProperty || geometry.AsDynamicTriShape())))
				return false;
			const auto counts = tri->GetTrishapeRuntimeData();
			const auto slice = RigidIndexSlice(geometry, counts.triangleCount, renderingMetadata);
			if (!slice)
				return false;
			auto desc = runtime.vertexDesc;
			const MeshKey key{ reinterpret_cast<uintptr_t>(&geometry), reinterpret_cast<uintptr_t>(runtime.rendererData->rawVertexData),
				reinterpret_cast<uintptr_t>(runtime.rendererData->rawIndexData), uintptr_t(counts.vertexCount),
				uintptr_t(counts.triangleCount), uintptr_t(desc.GetSize()),
				(renderingMetadata || illuminationMetadata) && runtime.shaderProperty ? reinterpret_cast<uintptr_t>(runtime.shaderProperty->material) : 0,
				renderingMetadata ? reinterpret_cast<uintptr_t>(runtime.alphaProperty.get()) : 0, uintptr_t(slice->first), uintptr_t(slice->second) };
			const auto found = moverMeshes.find(key);
			if (found == moverMeshes.end())
				return false;
			const auto& mesh = *found->second;
			const uint32_t mask = (participation.receiver ? kDynamicReceiver : 0u) | (participation.caster ? kDynamicCaster : 0u);
			if (mesh.lastFrame != frame || mesh.lastOwnerValidation != frame || mesh.lastObservedMask != mask ||
				mesh.ownerEpoch != DX12::WorkloadBudget().ObservationEpoch() ||
				mesh.parentIdentity != reinterpret_cast<uintptr_t>(geometry.parent) || mesh.lastObservedTransform != Rows(geometry.world))
				return false;
			if (renderingMetadata)
				return true;
			const auto& position = geometry.world.translate;
			const auto distance = DX12::LightInfluenceDistance(double(position.x) - moverPlayerPosition[0],
				double(position.y) - moverPlayerPosition[1], double(position.z) - moverPlayerPosition[2], 0);
			return !DX12::TaskScheduler::AdmitEngineWork(DX12::EngineWork::RenderObservation, key[0], frame, frame, distance);
		}

		void ExcludeRigidMover(RE::BSGeometry& geometry, uint32_t frame, uint32_t scope)
		{
			if (renderingMetadata) {
				// Explicit exclusion supersedes the normal pose-age window. Never
				// republish an excluded prop as a second copy of an actor surface.
				const auto id = reinterpret_cast<uintptr_t>(&geometry);
				if (combined && combined->scope == scope && std::ranges::binary_search(combined->rigidIdentities, id))
					combined.reset();
				if (pendingMovers && pendingMovers->scope == scope &&
					std::ranges::binary_search(pendingMovers->requestedIdentities, id))
					pendingMovers->excluded.insert(id);
			}
			if (moverScope != scope || moverFrame != frame || !seenMovers.erase(&geometry))
				return;
			if (std::erase_if(movers, [&](const auto& mover) { return mover.mesh->geometry.get() == &geometry; }))
				++moverRevision;
		}

		/** @brief Returns the revision counter for rigid mover changes. */
		uint64_t MoverRevision() const { return moverRevision; }
		/** @brief Returns the revision counter for actor frame changes. */
		uint64_t ActorRevision() const { return actorRevision; }
		/** @brief Reports whether completed actor work awaits harvesting for a scope. */
		bool HasCompletedActorWork(uint32_t scope) const
		{
			if (pendingMovers && pendingMovers->scope == scope && pendingMovers->done.load(std::memory_order_acquire))
				return true;
			return pendingActors && pendingActors->scope == scope &&
			       (pendingActors->readyGroups.load(std::memory_order_acquire) & ~pendingActors->harvestedGroups) != 0;
		}

		/** @brief Resets mover and actor observations. */
		void Reset()
		{
			if (pendingMovers)
				pendingMovers->canceled.store(true, std::memory_order_release);
			CancelActorWork();
			++moverRevision;
			refreshedMoverFrame = UINT32_MAX;
			combined.reset();
			for (auto& actor : actorFrames)
				actor.reset();
			attemptedFrame = attemptedActorFrame = UINT32_MAX;
			attemptedScope = attemptedActorScope = 0;
			moverFrame = UINT32_MAX;
			moverScope = 0;
			movers.clear();
			seenMovers.clear();
			moverMeshes.clear();
			for (auto& cache : actorInfluences)
				cache.Trim(0);
		}
		/** @brief Returns the published character caster frame for a frame and scope. */
		std::shared_ptr<const CharacterCasterFrame> Get(uint32_t frame, uint32_t scope) const
		{
			const bool playerAvailable = renderingMetadata && actorFrames[1] && actorFrames[1]->Submitted(frame, scope);
			if (combined && combined->Submitted(frame, scope) && (!playerAvailable || combined->playerSource))
				return combined;
			if (playerAvailable)
				return actorFrames[1];
			for (const auto& actor : actorFrames)
				if (actor && actor->Submitted(frame, scope))
					return actor;
			return nullptr;
		}
		// The early offer can overlap the worker. At the final offer an isolated
		// actor is not a substitute for the scene that includes the room's movers.
		bool HarvestForRendering(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, bool finalOffer, bool requireScene)
		{
			if (!renderingMetadata || !scope)
				return true;
			HarvestActorWork(scope);
			HarvestMovers(frame, scope);
			if (!finalOffer)
				return true;
			if (combinedMoversVersion != moverRevision || combinedActorsVersion != actorRevision || !combined ||
				!combined->Submitted(frame, scope))
				PublishMovers(backend, frame, scope);
			if (!requireScene || HasSceneCoverage(frame, scope))
				return true;

			// Wait only for CPU submission, never for GPU execution. An early
			// snapshot superseded by late draws gets one retry within the same budget.
			ZoneScopedN("DX12::Characters::AwaitSceneSubmission");
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
			for (unsigned attempt = 0; attempt < 2 && pendingMovers; ++attempt) {
				const auto work = pendingMovers;
				const bool superseded = work->moversVersion != moverRevision || work->actorsVersion != actorRevision;
				{
					std::unique_lock lock(work->completionMutex);
					if (!work->submittedEvent.wait_until(lock, deadline, [&] { return work->done.load(std::memory_order_acquire); }))
						break;
				}
				HarvestMovers(frame, scope);
				if (HasSceneCoverage(frame, scope))
					return true;
				if (attempt != 0 || !superseded || std::chrono::steady_clock::now() >= deadline)
					break;
				PublishMovers(backend, frame, scope);
			}
			return HasSceneCoverage(frame, scope);
		}
		int64_t PoseAge(uint32_t group, uint32_t frame, uint32_t scope) const
		{
			const auto& actor = actorFrames[group];
			return actor && actor->Submitted(frame, scope) ? int64_t(frame - actor->frame) : -1;
		}
		/** @brief Returns the last character preparation failure. */
		const std::string& Failure() const { return failure; }
		/** @brief Returns the count of rejected character parts. */
		uint32_t RejectedParts() const { return rejectedParts; }

		/** @brief Submits actor preparation work for the current frame. */
		void PrepareActors(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval)
		{
			if (!scope || (attemptedActorFrame == frame && attemptedActorScope == scope))
				return;
			HarvestActorWork(scope);
			for (auto& slot : moverSlots)
				if (slot && slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					slot->actorSource.reset();
					slot->playerSource.reset();
					slot->worldBodySource.reset();
					slot->rigidResources.clear();
				}
			if (pendingActors)
				return;
			attemptedActorFrame = frame;
			attemptedActorScope = scope;
			rejectedParts = 0;
			std::array<bool, kActorGroupCount> capture{};
			for (uint32_t group = 0; group < actorFrames.size(); ++group) {
				const uint32_t interval = group == 0 ? npcInterval : playerInterval;
				if (group == kWorldBodyGroup && (!renderingMetadata || !firstPersonView))
					continue;
				const auto& actor = actorFrames[group];
				capture[group] = !(actor && actor->Submitted(frame, scope) && frame - actor->frame < interval);
			}
			if (!capture[0] && !capture[1] && !capture[kWorldBodyGroup])
				return;
			std::shared_ptr<ActorWork> work;
			try {
				work = std::make_shared<ActorWork>();
				work->backend = { backend.d3d12Device, backend.commandQueue };
				work->frame = frame;
				work->scope = scope;
			} catch (...) {
				failure = "Character work allocation failed";
				return;
			}
			bool admitted = false;
			for (uint32_t group = 0; group < actorFrames.size(); ++group) {
				const uint32_t interval = group == 0 ? npcInterval : playerInterval;
				if (capture[group]) {
					CaptureActorInput(backend, group, interval, work->inputs[group]);
					admitted |= work->inputs[group].admitted;
				}
			}
			pendingActors = work;
			if (!admitted) {
				work->readyGroups.store((1u << kActorGroupCount) - 1u, std::memory_order_release);
				work->done.store(true, std::memory_order_release);
				HarvestActorWork(scope);
				return;
			}
			try {
				if (auto scheduler = DX12::GetTaskScheduler()) {
					work->scheduler = scheduler;
					if (scheduler->TrySubmit(DX12::TaskLane::CharacterPrepare, [owner = this, work] { RunActorWork(owner, work); }))
						return;
				}
			} catch (...) {}
			pendingActors.reset();
			TracyPlot("DX12.Characters.DeferredSubmission", int64_t(1));
		}

		/** @brief Captures rigid movers and prepares actor casters for a frame. */
		void Prepare(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval)
		{
			if (!scope)
				return;
			RefreshKnownMovers(frame, scope);
			PrepareActors(backend, frame, scope, npcInterval, playerInterval);
			// The early refresh contains only previously verified live references.
			// Draw-only movers have not been observed yet, so do not discard their
			// last age-validated scene here in favor of an actor-only submission.
			if (renderingMetadata && (!movers.empty() || !combined || !combined->rigidInstances))
				PublishMovers(backend, frame, scope);
		}

		/** @brief Publishes rigid mover casters for the current frame. */
		void Publish(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval)
		{
			if (!scope)
				return;
			RefreshKnownMovers(frame, scope);
			HarvestActorWork(scope);
			HarvestMovers(frame, scope);
			if (attemptedFrame == frame && attemptedScope == scope && attemptedMoverRevision == moverRevision && attemptedActorRevision == actorRevision)
				return;
			PrepareActors(backend, frame, scope, npcInterval, playerInterval);
			HarvestActorWork(scope);
			attemptedFrame = frame;
			attemptedScope = scope;
			attemptedMoverRevision = moverRevision;
			attemptedActorRevision = actorRevision;
			// Retain the last valid combined publication until a replacement is submitted.
			if (!renderingMetadata || (combined && !combined->Submitted(frame, scope)))
				combined.reset();
			TracyPlot("DX12.Characters.PendingPreparation", int64_t(pendingActors != nullptr));
			if (renderingMetadata)
				TracyPlot("DX12.Characters.WorldBodyPoseAge", PoseAge(kWorldBodyGroup, frame, scope));
			TracyPlot("DX12.Characters.NPCPoseAge", PoseAge(0, frame, scope));
			TracyPlot("DX12.Characters.PlayerPoseAge", PoseAge(1, frame, scope));
			PublishMovers(backend, frame, scope);
			std::erase_if(moverMeshes, [&](const auto& entry) { return frame - entry.second->lastFrame > kMoverRetentionFrames; });
		}

	private:
		bool HasSceneCoverage(uint32_t frame, uint32_t scope) const
		{
			const bool hasMovers = moverFrame == frame && moverScope == scope && !movers.empty();
			const auto active = [&](size_t i) { return actorFrames[i] && actorFrames[i]->Submitted(frame, scope); };
			const bool npc = active(0), player = active(1), body = active(kWorldBodyGroup);
			if (!hasMovers && !(npc && player) && !(body && (npc || player)))
				return true;
			if (!combined || !combined->Submitted(frame, scope) || (npc && !combined->actorSource) ||
				(player && !combined->playerSource) || (body && !combined->worldBodySource))
				return false;
			// A current snapshot can legitimately contain only actors when every
			// observed mover was reconciled with an actor surface.
			return !hasMovers || combined->rigidInstances || combinedMoversVersion == moverRevision;
		}

		void BeginMoverFrame(uint32_t frame, uint32_t scope)
		{
			if (renderingMetadata && moverFrame != frame && pendingMovers)
				HarvestMovers(frame, scope);
			if (moverScope != scope) {
				if (pendingMovers)
					pendingMovers->canceled.store(true, std::memory_order_release);
				moverMeshes.clear();
				moverScope = scope;
				moverFrame = refreshedMoverFrame = UINT32_MAX;
			}
			if (moverFrame != frame) {
				movers.clear();
				seenMovers.clear();
				moverFrame = frame;
				moverPlayerValid = false;
				if (const auto* player = globals::game::player) {
					const auto position = player->GetPosition();
					moverPlayerPosition = { position.x, position.y, position.z };
					moverPlayerValid = std::ranges::all_of(moverPlayerPosition, [](float v) { return std::isfinite(v); });
				}
				newMoverMeshes = 0;
				++moverRevision;
			}
		}

		void RefreshKnownMovers(uint32_t frame, uint32_t scope)
		{
			BeginMoverFrame(frame, scope);
			if (refreshedMoverFrame == frame)
				return;
			refreshedMoverFrame = frame;
			std::unordered_set<const RE::BSGeometry*> observed;
			std::unordered_map<const RE::TESObjectREFR*, const RE::NiAVObject*> ownerRoots;
			for (const auto& [key, mesh] : moverMeshes) {
				if (!mesh || (renderingMetadata && !mesh->refreshableOwner) || frame - mesh->lastFrame != 1u || !mesh->geometry ||
					!observed.insert(mesh->geometry.get()).second || mesh->geometry->GetAppCulled())
					continue;
				auto& geometry = *mesh->geometry.get();
				if (!renderingMetadata && DX12::WorkloadBudget().Stage() >= 6 && moverPlayerValid && mesh->hasTransform &&
					mesh->ownerEpoch == DX12::WorkloadBudget().ObservationEpoch() && mesh->parentIdentity &&
					mesh->parentIdentity == reinterpret_cast<uintptr_t>(geometry.parent)) {
					const auto pose = Rows(geometry.world);
					const auto& position = geometry.world.translate;
					const auto distance = DX12::LightInfluenceDistance(double(position.x) - moverPlayerPosition[0],
						double(position.y) - moverPlayerPosition[1], double(position.z) - moverPlayerPosition[2], 0);
					bool unchanged = Finite(pose);
					float movement = 0.0f;
					for (size_t i = 0; i < pose.size(); ++i) {
						const float delta = pose[i] - mesh->lastObservedTransform[i];
						if (i % 4 == 3)
							movement += delta * delta;
						else if (std::abs(delta) > 0.05f)
							unchanged = false;
					}
					unchanged &= movement < DX12::kSignificantMoverUnits * DX12::kSignificantMoverUnits;
					if (unchanged && !DX12::TaskScheduler::AdmitEngineWork(DX12::EngineWork::RigidRefresh, key[0], frame,
										 mesh->lastOwnerValidation, distance)) {
						ObserveRigidMover(geometry, frame, scope, false);
						continue;
					}
				}
				bool read = false;
				auto* reference = Util::FindSceneOwner(&geometry, false, &read, renderingMetadata ? NativeGeometry::kSceneOwnerDepth : 16u, renderingMetadata);
				if (!read || !reference)
					continue;
				const auto [ownerEntry, inserted] = ownerRoots.try_emplace(reference, nullptr);
				if (inserted && (renderingMetadata ?
						!reference->IsDeleted() && !reference->IsDisabled() && NativeGeometry::ClassifyPlacement(reference) == NativeGeometry::Placement::Live :
						reference->IsDynamicForm() && !reference->IsActor()) && reference->Is3DLoaded()) {
					const auto* cell = reference->GetParentCell();
					const bool exterior = cell && cell->IsExteriorCell();
					const auto* world = exterior ? reference->GetWorldspace() : nullptr;
					if (cell && cell->IsAttached() && (!exterior || world) &&
						scope == (world ? world->GetFormID() : cell->GetFormID()))
						ownerEntry->second = reference->Get3D(false);
				}
				const auto* referenceRoot = ownerEntry->second;
				if (!referenceRoot)
					continue;
				const RE::NiAVObject* ancestor = &geometry;
				for (uint32_t depth = 0; ancestor && ancestor != referenceRoot && depth < (renderingMetadata ? NativeGeometry::kSceneOwnerDepth : 16u); ++depth)
					ancestor = ancestor->parent;
				if (ancestor != referenceRoot)
					continue;
				mesh->lastOwnerValidation = frame;
				mesh->ownerEpoch = DX12::WorkloadBudget().ObservationEpoch();
				mesh->parentIdentity = reinterpret_cast<uintptr_t>(geometry.parent);
				ObserveRigidMover(geometry, frame, scope, false);
			}
			TracyPlot("DX12.Characters.MoverOwnerChecks", int64_t(ownerRoots.size()));
			TracyPlot("DX12.Characters.MoverGeometryChecks", int64_t(observed.size()));
		}

		void CaptureActorInput(const GraphicsBackend& backend, uint32_t group, uint32_t interval, ActorInput& input)
		{
			input.attempted = true;
			input.interval = interval;
			try {
				if (!Initialize(backend))
					return;
				if (completion->GetCompletedValue() == UINT64_MAX)
					return;
				auto& slots = actorSlots[group];
				std::shared_ptr<CharacterCasterFrame>* selected = nullptr;
				for (auto& slot : slots) {
					if (slot && slot->readyValue == UINT64_MAX) {
						const auto rescue = ++nextFence;
						if (SUCCEEDED(backend.commandQueue->Signal(completion.get(), rescue)))
							slot->readyValue = rescue;
					}
					if (!selected && (!slot || (slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue))))
						selected = &slot;
				}
				if (!selected) {
					input.failure = "Character caster frame pool busy";
					return;
				}
				input.viewModel = group == 1u && renderingMetadata && firstPersonView;
				input.playerViewEpoch = playerViewEpoch;
				if (input.viewModel)
					input.projectionCorrection = ViewModelProjection();
				Capture(group != 0u, actorInfluences[group], input, renderingMetadata, illuminationMetadata);
				input.rejected = input.snapshot.rejected;
				if (input.pendingParts.empty() && (input.snapshot.vertices.empty() || input.snapshot.indices.empty())) {
					actorInfluences[group].Trim(input.snapshot.parts);
					input.empty = true;
					input.failure = "No admitted character parts";
					return;
				}
				input.slot = size_t(selected - slots.data());
				input.admitted = true;
			} catch (const std::exception& e) {
				input.failure = e.what();
			}
		}

		// Model-space body maps often omit the mesh normal. Reconstruct the
		// growth axis from validated bind-pose triangles in that case, while
		// retaining the canonical posed axes used by the normal-map shader.
		static std::vector<uint32_t> ShellNormals(const Snapshot& snapshot, const CharacterPart& part)
		{
			std::vector<uint32_t> normals(part.vertexCount);
			const bool authored = (part.attributes->flags & NativeGeometry::kGeometryHasNormal) != 0;
			std::vector<std::array<float, 3>> accumulated;
			if (!authored)
				accumulated.resize(part.vertexCount);
			const auto begin = size_t(part.firstPrimitive) * 3;
			const auto end = begin + size_t(part.primitiveCount) * 3;
			for (size_t t = begin; t < end; t += 3) {
				const auto* indices = snapshot.indices.data() + t;
				for (size_t j = 0; j < 3; ++j)
					if (indices[j] - part.firstVertex >= part.vertexCount)
						return {};
				if (authored)
					continue;
				const auto& a = snapshot.vertices[indices[0]].position;
				const auto& b = snapshot.vertices[indices[1]].position;
				const auto& c = snapshot.vertices[indices[2]].position;
				for (size_t axis = 0; axis < 3; ++axis) {
					const auto u = (axis + 1) % 3, v = (axis + 2) % 3;
					const float component = (b[u]-a[u])*(c[v]-a[v]) - (b[v]-a[v])*(c[u]-a[u]);
					for (size_t j = 0; j < 3; ++j)
						accumulated[indices[j] - part.firstVertex][axis] += component;
				}
			}
			for (uint32_t j = 0; j < part.vertexCount; ++j) {
				if (authored) {
					normals[j] = part.attributes->vertices[j].normal & 0x00ffffffu;
					continue;
				}
				const auto& normal = accumulated[j];
				const float length = std::sqrt(normal[0]*normal[0] + normal[1]*normal[1] + normal[2]*normal[2]);
				if (!(length > 1e-8f) || !std::isfinite(length))
					continue;
				for (uint32_t axis = 0; axis < 3; ++axis)
					normals[j] |= uint32_t(std::clamp(normal[axis]/length * 0.5f + 0.5f, 0.f, 1.f) * 255.f + 0.5f) << (axis*8u);
			}
			// A zero growth direction on all three corners would duplicate a root
			// triangle. Fall back to the virtual path for that source instead.
			for (size_t t = begin; t < end; t += 3)
				if (!(normals[snapshot.indices[t]-part.firstVertex] | normals[snapshot.indices[t+1]-part.firstVertex] |
					normals[snapshot.indices[t+2]-part.firstVertex]))
					return {};
			return normals;
		}

		// Spread complete layers across the surviving actor parts. Never
		// duplicate a TLAS instance or remove an original triangle to fit fur.
		static void AppendFurShells(Snapshot& snapshot)
		{
			auto& parts = snapshot.partRecords;
			if (std::ranges::none_of(parts, [](const auto& p) { return bool(p.furMotion); }))
				return;
			snapshot.rootParts = parts.size();
			snapshot.rootVertices = snapshot.vertices.size();
			snapshot.rootIndices = snapshot.indices.size();
			snapshot.rootBones = snapshot.bones.size();
			size_t vertices = std::min<size_t>(kMaxVertices / 2, kMaxVertices - snapshot.rootVertices);
			size_t indices = std::min<size_t>(kMaxIndices / 2, kMaxIndices - snapshot.rootIndices);
			size_t extra = 0;
			for (uint32_t level = 0; level < 32u && extra < kMaxParts; ++level) {
				const auto before = extra;
				for (auto& part : parts) {
					if (extra >= kMaxParts)
						break;
					if (!part.furMotion || part.furMotion->Layers() <= float(level) || !part.attributes ||
						part.attributes->vertices.size() != part.vertexCount || part.vertexCount > vertices ||
						size_t(part.primitiveCount)*3 > indices ||
						!NativeGeometry::ValidDynamicRange(part.firstVertex, part.vertexCount, uint32_t(snapshot.rootVertices)) ||
						!NativeGeometry::ValidDynamicRange(part.firstPrimitive, part.primitiveCount, uint32_t(snapshot.rootIndices/3)))
						continue;
					vertices -= part.vertexCount;
					indices -= size_t(part.primitiveCount)*3;
					++part.shellCount;
					++extra;
				}
				if (before == extra)
					break;
			}
			if (!extra)
				return;

			parts.reserve(snapshot.rootParts + extra);
			for (size_t i = 0; i < snapshot.rootParts; ++i) {
				auto& root = parts[i];
				if (!root.shellCount)
					continue;
				const auto normals = ShellNormals(snapshot, root);
				if (normals.empty()) {
					root.shellCount = 0;
					continue;
				}
				// Upper halves are free on the four bind-pose bone indices.
				// Only the native shader reads them. No vertex stride change.
				static_assert(kMaxBones + 14u*kMaxParts < 65535u);
				const uint32_t motion = uint32_t(snapshot.bones.size());
				const auto& palette = root.furMotion->palette;
				snapshot.bones.insert(snapshot.bones.end(), palette.begin(), palette.end());
				// Growth, droop, wind/inertia, contact compression and bounded touch push.
				snapshot.furMargin = std::max(snapshot.furMargin, 4.0 * double(palette[0][0]) + 3.0);
				for (uint32_t layer = 1; layer <= root.shellCount; ++layer) {
					CharacterPart shell = root;
					shell.shellIndex = layer;
					shell.firstVertex = uint32_t(snapshot.vertices.size());
					shell.firstPrimitive = uint32_t(snapshot.indices.size() / 3);
					const auto height = uint32_t(NativeGeometry::FurMotion::ShellHeight(layer) * 65535.f + 0.5f);
					for (uint32_t j = 0; j < root.vertexCount; ++j) {
						auto vertex = snapshot.vertices[root.firstVertex + j];
						vertex.bones[0] |= motion << 16u;
						vertex.bones[1] |= height << 16u;
						vertex.bones[2] |= normals[j] << 16u;
						vertex.bones[3] |= normals[j] & 0xffff0000u;
						snapshot.vertices.push_back(vertex);
					}
					const auto first = size_t(root.firstPrimitive)*3;
					for (size_t j = 0; j < size_t(root.primitiveCount)*3; ++j)
						snapshot.indices.push_back(shell.firstVertex + (snapshot.indices[first+j] - root.firstVertex));
					parts.push_back(std::move(shell));
				}
			}
			TracyPlot("DX12.Characters.FurLayers", int64_t(parts.size() - snapshot.rootParts));
		}

		static void RunActorWork(NativeCharacterCasters* owner, const std::shared_ptr<ActorWork>& work) noexcept
		{
			if (work->started.exchange(true, std::memory_order_acq_rel))
				return;
			for (uint32_t group : { 1u, 0u, kWorldBodyGroup }) {
				auto& input = work->inputs[group];
				if (input.admitted) {
					try {
						auto& cache = owner->actorInfluences[group];
						DecodeActorParts(input, cache);
						cache.Trim(input.snapshot.parts);
						if (owner->renderingMetadata) {
							auto& snapshot = input.snapshot;
							const auto status = NativeGeometry::ReconcileActorParts(snapshot.partRecords, snapshot.indices);
							snapshot.parts -= status.removed;
							if (group == 1u) {
								TracyPlot("DX12.Characters.PlayerMissingKept", int64_t(status.missing - status.missingRemoved));
								TracyPlot("DX12.Characters.PlayerDuplicatesRemoved", int64_t(status.removed));
							} else if (group == 0u) {
								TracyPlot("DX12.Characters.NPCDuplicatesRemoved", int64_t(status.removed));
							}
							if (input.viewModel)
								ApplyViewModelProjection(snapshot, input.projectionCorrection);
							AppendFurShells(snapshot);
							// Hash connectivity relative to this mesh on the preparation
							// worker. Changes elsewhere in the BLAS do not change this key.
							for (auto& part : snapshot.partRecords) {
								const size_t offset = size_t(part.firstPrimitive) * 3;
								const size_t count = size_t(part.primitiveCount) * 3;
								if (!count || offset > snapshot.indices.size() || count > snapshot.indices.size() - offset)
									continue;
								uint64_t key = 14695981039346656037ull;
								for (size_t j = offset; j < offset + count; ++j) {
									const auto local = snapshot.indices[j] - part.firstVertex;
									if (local >= part.vertexCount) {
										key = 0;
										break;
									}
									key = (key ^ local) * 1099511628211ull;
								}
								if (part.shellIndex && key)
									key = (key ^ (uint64_t(part.shellIndex) << 32)) * 1099511628211ull;
								part.localTopology = key;
							}
						}
						input.rejected = input.snapshot.rejected;
						if (!input.snapshot.vertices.empty() && !input.snapshot.indices.empty())
							owner->RecordActor(work->backend, work->frame, work->scope, group, input);
						else {
							input.empty = true;
							input.failure = "No admitted character parts";
						}
					} catch (...) {
						try {
							input.failure = "Character native preparation failed";
						} catch (...) {}
					}
				}
				input.pendingParts.clear();
				input.snapshot = {};
				work->readyGroups.fetch_or(1u << group, std::memory_order_release);
			}
			work->done.store(true, std::memory_order_release);
			work->done.notify_all();
		}

		void HarvestActorWork(uint32_t scope)
		{
			const bool activeViewModel = renderingMetadata && InViewModelCamera();
			if (firstPersonView != activeViewModel) {
				firstPersonView = activeViewModel;
				++playerViewEpoch;
				// Discard both previous role assignments even if the worker has
				// not yet published either group for the new camera.
				attemptedActorFrame = UINT32_MAX;
				actorFrames[1].reset();
				actorFrames[kWorldBodyGroup].reset();
				combined.reset();
				++actorRevision;
			}
			if (!pendingActors)
				return;
			const auto work = pendingActors;
			const bool done = work->done.load(std::memory_order_acquire);
			const uint32_t ready = work->readyGroups.load(std::memory_order_acquire) & ~work->harvestedGroups;
			if (work->scope == scope) {
				for (uint32_t group = 0; group < work->inputs.size(); ++group) {
					if (!(ready & (1u << group)))
						continue;
					auto& input = work->inputs[group];
					if (!input.attempted)
						continue;
					rejectedParts += input.rejected;
					failure = std::move(input.failure);
					if (renderingMetadata && group != 0u && input.playerViewEpoch != playerViewEpoch)
						continue;
					if (input.result || input.empty) {
						// Keep an admitted pose through a transient empty capture, not through an empty NPC population.
						if (renderingMetadata && (group == 1u || input.observedActors != 0) && input.empty && !input.result &&
							actorFrames[group] && actorFrames[group]->Submitted(work->frame, scope))
							continue;
						actorFrames[group] = std::move(input.result);
						++actorRevision;
					}
				}
			}
			work->harvestedGroups |= ready;
			if (done)
				pendingActors.reset();
		}

		void CancelActorWork()
		{
			if (!pendingActors)
				return;
			auto work = std::move(pendingActors);
			if (work->done.load(std::memory_order_acquire))
				return;
			if (!work->started.exchange(true, std::memory_order_acq_rel)) {
				for (auto& input : work->inputs) {
					input.pendingParts.clear();
					input.snapshot = {};
				}
				work->done.store(true, std::memory_order_release);
				work->done.notify_all();
				if (auto scheduler = work->scheduler.lock())
					scheduler->RecordCancellation(DX12::TaskLane::CharacterPrepare);
			}
			if (!work->done.load(std::memory_order_acquire)) {
				ZoneScopedN("DX12::Characters::WaitForTeardown");
				work->done.wait(false, std::memory_order_acquire);
			}
		}

		struct ActorAccelerationInputs
		{
			D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottomInput{}, topInput{};
			uint32_t vertexCount = 0, indexCount = 0, boneCount = 0;
			uint64_t positionBytes = 0, attributeBytes = 0;
			bool nonOpaque = false;
		};

		void BuildActorAccelerationInputs(const Snapshot& snapshot, ActorAccelerationInputs& inputs) const
		{
			auto& geometry = inputs.geometry;
			geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			inputs.nonOpaque = renderingMetadata && std::ranges::any_of(snapshot.partRecords,
				[](const CharacterPart& part) { return part.shellIndex != 0u || part.alphaTest || part.material.translucency != 0u; });
			geometry.Flags = inputs.nonOpaque ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			geometry.Triangles.VertexCount = UINT(snapshot.vertices.size());
			geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geometry.Triangles.VertexBuffer.StrideInBytes = 12;
			geometry.Triangles.IndexCount = UINT(snapshot.indices.size());
			geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;

			auto& bottomInput = inputs.bottomInput;
			bottomInput.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			bottomInput.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			bottomInput.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
			                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
			bottomInput.NumDescs = 1;
			bottomInput.pGeometryDescs = &geometry;
			auto& topInput = inputs.topInput;
			topInput.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
			topInput.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			topInput.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
			                 D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
			topInput.NumDescs = 1;
			inputs.vertexCount = uint32_t(snapshot.vertices.size());
			inputs.indexCount = uint32_t(snapshot.indices.size());
			inputs.boneCount = uint32_t(snapshot.bones.size());
			inputs.positionBytes = snapshot.vertices.size() * 12ull;
			inputs.attributeBytes = renderingMetadata ? snapshot.vertices.size() * sizeof(NativeGeometry::VertexAttributes) : 0;
		}

		static void PrepareActorBuildSizing(ID3D12Device5* device, ActorBuildSizing& sizing, const Snapshot& snapshot,
			const ActorAccelerationInputs& inputs)
		{
			constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			if (sizing.vertices != inputs.vertexCount || sizing.indices != inputs.indexCount || sizing.bones != inputs.boneCount || sizing.nonOpaque != inputs.nonOpaque) {
				ActorBuildSizing nextSizing{};
				device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs.bottomInput, &nextSizing.bottom);
				device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs.topInput, &nextSizing.top);
				if (!nextSizing.bottom.ResultDataMaxSizeInBytes || !nextSizing.top.ResultDataMaxSizeInBytes ||
					!nextSizing.bottom.ScratchDataSizeInBytes || !nextSizing.top.ScratchDataSizeInBytes)
					throw std::runtime_error("Character caster AS unsupported");
				nextSizing.scratchBytes = std::max({ nextSizing.bottom.ScratchDataSizeInBytes, nextSizing.top.ScratchDataSizeInBytes,
					nextSizing.bottom.UpdateScratchDataSizeInBytes, nextSizing.top.UpdateScratchDataSizeInBytes });
				const auto add = [&](uint64_t bytes, D3D12_RESOURCE_FLAGS flags) {
					const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
					const auto size = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!size || size == UINT64_MAX || size > UINT64_MAX - nextSizing.allocationBytes)
						throw std::runtime_error("Character caster allocation unsupported");
					nextSizing.allocationBytes += size;
				};
				add(nextSizing.bottom.ResultDataMaxSizeInBytes, uav);
				add(nextSizing.top.ResultDataMaxSizeInBytes, uav);
				add(nextSizing.scratchBytes, uav);
				add(inputs.positionBytes, uav);
				if (inputs.attributeBytes) {
					add(inputs.attributeBytes, D3D12_RESOURCE_FLAG_NONE);
					add(inputs.attributeBytes, uav);
				}
				add(snapshot.vertices.size() * sizeof(Vertex), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.bones.size() * sizeof(Bone), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.indices.size() * sizeof(uint32_t), D3D12_RESOURCE_FLAG_NONE);
				add(sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_RESOURCE_FLAG_NONE);
				nextSizing.vertices = inputs.vertexCount;
				nextSizing.indices = inputs.indexCount;
				nextSizing.bones = inputs.boneCount;
				nextSizing.nonOpaque = inputs.nonOpaque;
				sizing = nextSizing;
			}
		}

		bool PrepareActorFrameResources(ID3D12Device5* device, uint32_t frame, uint32_t scope, uint32_t group, ActorInput& input,
			const ActorAccelerationInputs& inputs, const ActorBuildSizing& sizing,
			std::shared_ptr<CharacterCasterFrame>* selected, std::shared_ptr<CharacterCasterFrame>& next,
			bool& reuse, bool& refit, bool& sameTopology, bool& reusedUnsubmitted)
		{
			auto& snapshot = input.snapshot;
			constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			const auto& bottomInfo = sizing.bottom;
			const auto& topInfo = sizing.top;
			const auto scratchBytes = sizing.scratchBytes;
			const auto required = sizing.allocationBytes;
			const auto fits = [](const auto& resource, uint64_t bytes) {
				return resource && resource->GetDesc().Width >= bytes;
			};
			reuse = *selected && (*selected)->allocator && (*selected)->commands &&
			        fits((*selected)->bottom, bottomInfo.ResultDataMaxSizeInBytes) && fits((*selected)->acceleration, topInfo.ResultDataMaxSizeInBytes) &&
			        fits((*selected)->scratch, scratchBytes) && fits((*selected)->positions, inputs.positionBytes) &&
			        fits((*selected)->bind, snapshot.vertices.size() * sizeof(Vertex)) && fits((*selected)->palette, snapshot.bones.size() * sizeof(Bone)) &&
			        fits((*selected)->indices, snapshot.indices.size() * sizeof(uint32_t)) && fits((*selected)->instance, sizeof(D3D12_RAYTRACING_INSTANCE_DESC)) &&
			        (!renderingMetadata || (fits((*selected)->bindAttributes, inputs.attributeBytes) && fits((*selected)->posedAttributes, inputs.attributeBytes)));
			if (!reuse) {
				uint64_t tracked = 0;
				for (const auto& pool : actorSlots)
					for (const auto& slot : pool)
						if (slot)
							tracked += slot->allocationBytes;
				const auto allowance = budget.Query(device, tracked);
				if (!allowance.localBudget || required > allowance.effectiveBytes ||
					tracked > allowance.effectiveBytes - required) {
					return false;
				}
			}

			constexpr uint32_t kMaxActorRefits = 16;
			sameTopology = reuse && (*selected)->topologyIndices == snapshot.indices;
			refit = sameTopology && bottomInfo.UpdateScratchDataSizeInBytes && topInfo.UpdateScratchDataSizeInBytes &&
			        (*selected)->vertices == snapshot.vertices.size() && (*selected)->nonOpaqueActor == inputs.nonOpaque &&
			        (*selected)->actorRefits < kMaxActorRefits;
			reusedUnsubmitted = reuse;
			next = reuse ? *selected : std::make_shared<CharacterCasterFrame>();
			next->frame = frame;
			next->scope = scope;
			next->allowedAge = renderingMetadata ? kFullNativeCharacterPoseAge : DX12::kMaximumCharacterPoseAge;
			next->validateSourceAge = false;
			next->nonOpaqueActor = inputs.nonOpaque;
			next->viewModel = input.viewModel;
			next->worldBody = group == kWorldBodyGroup;
			next->parts = snapshot.parts;
			next->vertices = uint32_t(snapshot.vertices.size());
			next->triangles = uint32_t(snapshot.indices.size() / 3);
			if (renderingMetadata || illuminationMetadata) {
				next->surfaces = { { group == 0 ? CharacterSurface::Kind::NPCGroup :
					(group == kWorldBodyGroup ? CharacterSurface::Kind::WorldBody :
						(input.viewModel ? CharacterSurface::Kind::ViewModel : CharacterSurface::Kind::PlayerGroup)),
					next->triangles, 0, { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 } } };
				if (renderingMetadata)
					next->surfaces.front().partRecords = std::make_shared<const std::vector<CharacterPart>>(std::move(snapshot.partRecords));
				else
					next->surfaces.front().illumination = std::move(snapshot.illumination);
			}
			next->bounds = snapshot.Bounds();
			TracyPlot("DX12.Characters.ReusedTopologyParts", int64_t(snapshot.reusedTopology));
			if (!reuse)
				next->allocationBytes = required;
			next->root = root;
			next->pipeline = pipeline;
			next->readyFence = completion;
			if (!reuse) {
				next->bind = Table(device, snapshot.vertices, L"NativeLLF::CharacterSkinBind");
				next->palette = Table(device, snapshot.bones, L"NativeLLF::CharacterSkinPalette");
				next->indices = Table(device, snapshot.indices, L"NativeLLF::CharacterSkinIndices");
				const auto buffer = [&](uint64_t bytes, D3D12_RESOURCE_STATES state, const wchar_t* name) {
					return Buffer(device, bytes, D3D12_HEAP_TYPE_DEFAULT, state, uav, name);
				};
				next->positions = buffer(inputs.positionBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::CharacterSkinPositions");
				if (renderingMetadata) {
					next->bindAttributes = Buffer(device, inputs.attributeBytes, D3D12_HEAP_TYPE_UPLOAD,
						D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, L"NativeLLF::CharacterBindAttributes");
					next->posedAttributes = buffer(inputs.attributeBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::CharacterPosedAttributes");
				}
				next->scratch = buffer(scratchBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::CharacterSkinBLASScratch");
				next->bottom = buffer(bottomInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::CharacterSkinBLAS");
				next->acceleration = buffer(topInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::CharacterSkinTLAS");
			} else {
				UpdateTable(next->bind.get(), snapshot.vertices);
				UpdateTable(next->palette.get(), snapshot.bones);
				if (!sameTopology)
					UpdateTable(next->indices.get(), snapshot.indices);
			}
			if (renderingMetadata || illuminationMetadata) {
				auto& surface = next->surfaces.front();
				surface.renderPositions = next->positions;
				surface.renderIndices = next->indices;
				surface.vertexCount = next->vertices;
			}
			if (renderingMetadata) {
				auto& surface = next->surfaces.front();
				surface.bindVertices = next->bind;
				// Match the exact global BLAS vertex order, including holes for parts with no attributes.
				std::vector<NativeGeometry::VertexAttributes> attributes(next->vertices);
				auto publication = std::make_shared<CharacterAttributes>();
				publication->buffer = next->posedAttributes;
				publication->posed = true;
				publication->offsets.resize(surface.partRecords->size(), UINT32_MAX);
				for (size_t i = 0; i < surface.partRecords->size(); ++i) {
					const auto& part = (*surface.partRecords)[i];
					if (!part.attributes || part.attributes->vertices.size() != part.vertexCount ||
						!NativeGeometry::ValidDynamicRange(part.firstVertex, part.vertexCount, next->vertices))
						continue;
					std::copy(part.attributes->vertices.begin(), part.attributes->vertices.end(), attributes.begin() + part.firstVertex);
					if (part.material.kind == NativeMaterials::Kind::Eye && (part.attributes->flags & NativeGeometry::kGeometryHasEye)) {
						// Transform position minus the selected center by the vertex's
						// actual skin matrix. Translation cancels in this difference.
						const auto& left = part.material.pbr.subsurface;
						const auto& right = part.material.pbr.coat;
						for (uint32_t j = part.firstVertex; j < part.firstVertex + part.vertexCount; ++j) {
							auto& packed = attributes[j].normal;
							const float selector = float(packed >> 24u) / 255.f;
							std::array<float, 3> delta;
							for (uint32_t axis = 0; axis < 3; ++axis)
								delta[axis] = snapshot.vertices[j].position[axis] - std::lerp(left[axis], right[axis], selector);
							const float len = std::sqrt(delta[0]*delta[0] + delta[1]*delta[1] + delta[2]*delta[2]);
							if (!std::isfinite(len) || len <= 1e-8f) {
								packed = 0;
								continue;
							}
							packed = 0;
							for (uint32_t axis = 0; axis < 3; ++axis)
								packed |= uint32_t(std::clamp(delta[axis] / len * 0.5f + 0.5f, 0.f, 1.f) * 255.f + 0.5f) << (axis * 8u);
						}
					} else if (part.bindPose && (part.material.features & NativeMaterials::kModelSpaceNormal)) {
						for (uint32_t j = 0; j < part.vertexCount; ++j)
							attributes[part.firstVertex + j].tangent = 127u << 24u;
					}
					publication->offsets[i] = uint32_t(uint64_t(part.firstVertex) * sizeof(NativeGeometry::VertexAttributes));
				}
				UpdateTable(next->bindAttributes.get(), attributes);
				surface.renderAttributes = std::move(publication);
			}
			D3D12_RAYTRACING_INSTANCE_DESC instance{};
			instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
			instance.InstanceMask = next->VisibilityMask();
			instance.AccelerationStructure = next->bottom->GetGPUVirtualAddress();
			if (reuse) {
				UpdateTable(next->instance.get(), std::vector{ instance });
				DX::ThrowIfFailed(next->allocator->Reset());
				DX::ThrowIfFailed(next->commands->Reset(next->allocator.get(), pipeline.get()));
			} else {
				next->instance = Table(device, std::vector{ instance }, L"NativeLLF::CharacterSkinInstance");
				DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
				next->allocator->SetName(L"NativeLLF::CharacterAllocator");
				DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), pipeline.get(), IID_PPV_ARGS(next->commands.put())));
				next->commands->SetName(L"NativeLLF::CharacterCommands");
			}
			return true;
		}

		void RecordActorCommands(ID3D12Device5* device, const NativeActorBackend& backend,
			const std::shared_ptr<CharacterCasterFrame>& next, ActorAccelerationInputs& inputs,
			bool reuse, bool refit)
		{
			auto* cmd = next->commands.get();
			if (renderingMetadata) {
				if (reuse && next->readyValue)
					next->gpu.ReportBatch(Stats::actorBuildMs, "DX12.GPU.SkinAndActorASBatchMs");
				next->gpu.Initialize(device, backend.commandQueue.get());
				next->gpu.Mark(cmd);
			}
			if (reuse) {
				const auto writable = CD3DX12_RESOURCE_BARRIER::Transition(next->positions.get(),
					D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				cmd->ResourceBarrier(1, &writable);
				if (renderingMetadata) {
					const auto attributesWritable = CD3DX12_RESOURCE_BARRIER::Transition(next->posedAttributes.get(),
						D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cmd->ResourceBarrier(1, &attributesWritable);
				}
			}
			cmd->SetComputeRootSignature(root.get());
			cmd->SetComputeRootShaderResourceView(0, next->bind->GetGPUVirtualAddress());
			cmd->SetComputeRootShaderResourceView(1, next->palette->GetGPUVirtualAddress());
			cmd->SetComputeRootUnorderedAccessView(2, next->positions->GetGPUVirtualAddress());
			cmd->SetComputeRoot32BitConstant(3, next->vertices, 0);
			if (renderingMetadata) {
				cmd->SetComputeRootShaderResourceView(4, next->bindAttributes->GetGPUVirtualAddress());
				cmd->SetComputeRootUnorderedAccessView(5, next->posedAttributes->GetGPUVirtualAddress());
			}
			cmd->Dispatch((next->vertices + 63) / 64, 1, 1);
			auto positionsReady = CD3DX12_RESOURCE_BARRIER::Transition(next->positions.get(),
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			cmd->ResourceBarrier(1, &positionsReady);
			if (renderingMetadata) {
				const auto attributesReady = CD3DX12_RESOURCE_BARRIER::Transition(next->posedAttributes.get(),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				cmd->ResourceBarrier(1, &attributesReady);
			}
			inputs.geometry.Triangles.VertexBuffer.StartAddress = next->positions->GetGPUVirtualAddress();
			inputs.geometry.Triangles.IndexBuffer = next->indices->GetGPUVirtualAddress();
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
			build.Inputs = inputs.bottomInput;
			build.DestAccelerationStructureData = next->bottom->GetGPUVirtualAddress();
			if (refit) {
				build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
				build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
			}
			build.ScratchAccelerationStructureData = next->scratch->GetGPUVirtualAddress();
			cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
			const std::array barriers{ CD3DX12_RESOURCE_BARRIER::UAV(next->bottom.get()), CD3DX12_RESOURCE_BARRIER::UAV(next->scratch.get()) };
			cmd->ResourceBarrier(UINT(barriers.size()), barriers.data());
			build.Inputs = inputs.topInput;
			build.Inputs.InstanceDescs = next->instance->GetGPUVirtualAddress();
			build.DestAccelerationStructureData = next->acceleration->GetGPUVirtualAddress();
			build.SourceAccelerationStructureData = 0;
			if (refit) {
				build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
				build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
			}
			cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
			const auto ready = CD3DX12_RESOURCE_BARRIER::UAV(next->acceleration.get());
			cmd->ResourceBarrier(1, &ready);
			if (renderingMetadata)
				next->gpu.Finish(cmd);
			DX::ThrowIfFailed(cmd->Close());
		}

		void RecordActor(const NativeActorBackend& backend, uint32_t frame, uint32_t scope, uint32_t group, ActorInput& input)
		{
			ZoneScopedN("DX12::Characters::NativePrepare");
			auto* selected = &actorSlots[group][input.slot];
			auto& snapshot = input.snapshot;
			bool reusedUnsubmitted = false;
			try {
				auto device = backend.d3d12Device.try_as<ID3D12Device5>();
				if (!device)
					throw std::runtime_error("DXR device unavailable");
				ActorAccelerationInputs inputs{};
				BuildActorAccelerationInputs(snapshot, inputs);
				auto& sizing = actorSizing[group];
				PrepareActorBuildSizing(device.get(), sizing, snapshot, inputs);
				std::shared_ptr<CharacterCasterFrame> next;
				bool reuse = false, refit = false, sameTopology = false;
				if (!PrepareActorFrameResources(device.get(), frame, scope, group, input, inputs, sizing, selected, next, reuse, refit, sameTopology, reusedUnsubmitted)) {
					if (snapshot.furMargin > 0.0) {
						snapshot.DropShells();
						RecordActor(backend, frame, scope, group, input);
					} else {
						input.failure = "Character caster DXGI budget deferred";
					}
					return;
				}
				RecordActorCommands(device.get(), backend, next, inputs, reuse, refit);
				next->readyValue = UINT64_MAX;
				*selected = next;
				if (!sameTopology)
					next->topologyIndices = std::move(snapshot.indices);
				next->actorRefits = refit ? next->actorRefits + 1u : 0u;
				reusedUnsubmitted = false;
				ID3D12CommandList* lists[]{ next->commands.get() };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				const auto value = ++nextFence;
				DX::ThrowIfFailed(backend.commandQueue->Signal(completion.get(), value));
				next->readyValue = value;
				if (renderingMetadata && refit)
					Stats::refits.fetch_add(1, std::memory_order_relaxed);
				input.result = std::move(next);
				input.failure.clear();
			} catch (const std::exception& e) {
				if (reusedUnsubmitted && selected)
					selected->reset();
				input.failure = e.what();
			}
		}

		// Engine-owned geometry and observation state never enter the scheduler.
		// Only one job at a time can mutate a local mesh's GPU publication.
		struct RigidBuffers
		{
			std::shared_ptr<const DX12::IlluminationCapture> illumination;
			std::vector<std::array<float, 3>> positions;
			CasterBounds localBounds;
			uint64_t deformationTopology = 0;
			std::vector<uint32_t> indices;
			winrt::com_ptr<ID3D12Resource> blas;
			uint32_t triangleCount = 0;
			winrt::com_ptr<ID3D12Resource> renderPositions, renderIndices;
			std::shared_ptr<const CharacterAttributes> renderAttributes;
			uint32_t vertexCount = 0;
		};

		struct MoverInput
		{
			std::shared_ptr<RigidBuffers> mesh;
			std::shared_ptr<const std::vector<CharacterPart>> partRecords;
			uintptr_t identity = 0;
			Bone transform{};
			uint32_t mask = 0;
		};

		struct MoverWork
		{
			NativeActorBackend backend;
			VideoMemoryBudget budget;
			std::vector<MoverInput> inputs;
			// Only the engine thread touches these collections, including during late draws.
			std::vector<uintptr_t> requestedIdentities;
			std::unordered_set<uintptr_t> excluded;
			std::shared_ptr<CharacterCasterFrame> npc, player, worldBody, slot;
			winrt::com_ptr<ID3D12Fence> completion;
			uint32_t frame = 0, scope = 0, capacity = 0, buildLimit = 0;
			uint64_t signal = 0, moversVersion = 0, actorsVersion = 0, viewEpoch = 0;
			size_t slotIndex = 0;
			bool native = false, illumination = false, submitted = false;
			std::atomic<bool> canceled{ false }, done{ false };
			std::string failure;

			std::mutex completionMutex;
			std::condition_variable submittedEvent;

			~MoverWork()
			{
				// If the renderer was destroyed while work was running, this job
				// owns the slot through the queue fence without an owner-thread wait.
				if (slot && slot->readyValue && !GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					const auto value = slot->readyValue;
					RetireAfterFences(std::move(slot), backend.d3d12Device, { FencePoint(completion.get(), value) });
				}
			}
		};

		void HarvestMovers(uint32_t frame, uint32_t scope)
		{
			if (!pendingMovers || !pendingMovers->done.load(std::memory_order_acquire))
				return;
			auto work = std::move(pendingMovers);
			auto& slot = moverSlots[work->slotIndex];
			slot = std::move(work->slot);
			moverBudget = std::move(work->budget);
			if (!work->failure.empty()) {
				failure = std::move(work->failure);
				if (slot && !slot->readyValue)
					slot.reset();
				return;
			}
			if (!work->submitted) {
				if (slot && !slot->readyValue)
					slot.reset();
				return;
			}
			if (work->canceled.load(std::memory_order_acquire) || scope != work->scope ||
				work->viewEpoch != playerViewEpoch || !slot->Submitted(frame, scope))
				return;
			for (const auto id : work->excluded)
				if (std::ranges::binary_search(slot->rigidIdentities, id))
					return;
			if (work->native && work->actorsVersion != actorRevision &&
				((work->npc && !actorFrames[0]) || (work->player && !actorFrames[1]) ||
					(work->worldBody && !actorFrames[kWorldBodyGroup])))
				return;
			if (work->native && work->moversVersion != moverRevision) {
				// A later observation may have excluded a duplicate, replaced a
				// deforming mesh or moved a rigid prop. Only accept an exact match.
				if (moverFrame != frame || moverScope != scope || work->inputs.size() != movers.size() ||
					!std::equal(work->inputs.begin(), work->inputs.end(), movers.begin(), [](const auto& snapshot, const auto& live) {
						return snapshot.mesh == live.mesh->buffers && snapshot.partRecords == live.mesh->partRecords &&
							snapshot.transform == live.transform && snapshot.mask == live.mask;
					}))
					return;
			}
			combined = slot;
			combinedMoversVersion = moverRevision;
			combinedActorsVersion = work->actorsVersion;
			if (work->native)
				TracyPlot("DX12.Characters.CombinedPublicationAge", int64_t(frame - work->frame));
		}

		static void RecordMoverWork(MoverWork& work)
		{
			ZoneScopedN("DX12::Characters::CombinedPrepare");
			const auto& backend = work.backend;
			const auto device = backend.d3d12Device.try_as<ID3D12Device5>();
			if (!device || work.canceled.load(std::memory_order_acquire))
				return;
			const auto frame = work.frame, scope = work.scope;
			const auto& npc = work.npc;
			const auto& player = work.player;
			const auto& worldBody = work.worldBody;
			const bool multipleActors = (npc && player) || (worldBody && (npc || player));
			const bool hasMovers = !work.inputs.empty();
			const auto& next = work.slot;
			if (work.native && next->readyValue)
				next->gpu.ReportBatch(Stats::moverBuildMs, "DX12.GPU.MoverASBatchMs");
			const bool retiredLayout = work.native && next->readyValue && next->scope == scope && next->instance;
			next->readyValue = 0;
			next->frame = frame;
			next->scope = scope;
			next->allowedAge = work.native ? (hasMovers ? DX12::kMaximumCharacterPoseAge : kFullNativeCharacterPoseAge) : 0u;
			next->validateSourceAge = work.native;
			next->actorSource = npc;
			next->playerSource = player;
			next->worldBodySource = worldBody;
			next->parts = (npc ? npc->parts : 0u) + (player ? player->parts : 0u) + (worldBody ? worldBody->parts : 0u);
			next->vertices = (npc ? npc->vertices : 0u) + (player ? player->vertices : 0u) + (worldBody ? worldBody->vertices : 0u);
			next->triangles = (npc ? npc->triangles : 0u) + (player ? player->triangles : 0u) + (worldBody ? worldBody->triangles : 0u);
			next->rigidResources.clear();
			next->surfaces.clear();
			next->rigidInstances = 0;
			next->rigidIdentities.clear();
			next->bounds = {};
			constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			const auto makeBuffer = [&](uint64_t bytes, D3D12_RESOURCE_STATES state, const wchar_t* name, D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT) {
				const auto flags = heap == D3D12_HEAP_TYPE_DEFAULT ? uav : D3D12_RESOURCE_FLAG_NONE;
				const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
				const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (!allocation || allocation == UINT64_MAX || allocation > work.budget.Query(device.get(), 0).effectiveBytes)
					throw std::runtime_error("Rigid caster allocation exceeds DXGI allowance");
				return Buffer(device.get(), bytes, heap, state, flags, name);
			};
			if (!next->allocator) {
				DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
				next->allocator->SetName(L"NativeLLF::RigidMoverAllocator");
				DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), nullptr, IID_PPV_ARGS(next->commands.put())));
				next->commands->SetName(L"NativeLLF::RigidMoverCommands");
			} else {
				DX::ThrowIfFailed(next->allocator->Reset());
				DX::ThrowIfFailed(next->commands->Reset(next->allocator.get(), nullptr));
			}
			auto* cmd = next->commands.get();
			if (work.native) {
				next->gpu.Initialize(device.get(), backend.commandQueue.get());
				next->gpu.Mark(cmd);
			}
			std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
			instances.reserve(work.inputs.size() + kActorGroupCount);
			// A mover can join an actor between observation and submission.
			std::unordered_set<uintptr_t> actorObjects;
			uint32_t duplicateMovers = 0;
			for (const auto& actor : { npc, player, worldBody }) {
				if (!actor)
					continue;
				D3D12_RAYTRACING_INSTANCE_DESC instance{};
				instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
				instance.InstanceID = UINT(instances.size());
				instance.InstanceMask = actor->VisibilityMask();
				instance.AccelerationStructure = actor->bottom->GetGPUVirtualAddress();
				instances.push_back(instance);
				if (work.native || work.illumination) {
					if (!actor->surfaces.empty()) {
						const auto& surface = actor->surfaces.front();
						next->surfaces.push_back(surface);
						if (hasMovers && surface.partRecords) {
							for (const auto& part : *surface.partRecords)
								if (part.objectIdentity && part.primitiveCount)
									actorObjects.insert(part.objectIdentity);
						}
					} else
						next->surfaces.push_back({ actor == player ? CharacterSurface::Kind::PlayerGroup : CharacterSurface::Kind::NPCGroup,
							actor->triangles, 0, { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 } });
				}
				next->bounds.Include(actor->bounds);
			}
			std::vector<std::pair<std::shared_ptr<RigidBuffers>, winrt::com_ptr<ID3D12Resource>>> built;
			for (const auto& mover : work.inputs) {
				auto& mesh = *mover.mesh;
				if (!actorObjects.empty() && actorObjects.contains(mover.identity)) {
					++duplicateMovers;
					continue;
				}
				auto blas = mesh.blas;
				if (!blas) {
					const auto pending = std::ranges::find_if(built, [&](const auto& entry) { return entry.first == mover.mesh; });
					if (pending != built.end())
						blas = pending->second;
					else {
						if (built.size() >= work.buildLimit || mesh.positions.empty() || mesh.indices.empty())
							continue;
						auto positions = Table(device.get(), mesh.positions, L"NativeLLF::RigidMoverPositions");
						auto indices = Table(device.get(), mesh.indices, L"NativeLLF::RigidMoverIndices");
						if (work.native || work.illumination) {
							mesh.renderPositions = positions;
							mesh.renderIndices = indices;
							mesh.vertexCount = uint32_t(mesh.positions.size());
							if (work.native)
								mesh.renderAttributes = PublishCharacterAttributes(device.get(), mover.partRecords);
						}
						D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
						geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
						geometry.Flags = work.native && mover.partRecords && !mover.partRecords->empty() && (mover.partRecords->front().alphaTest || mover.partRecords->front().material.translucency != 0u) ?
							D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
						geometry.Triangles.VertexBuffer = { positions->GetGPUVirtualAddress(), sizeof(mesh.positions.front()) };
						geometry.Triangles.VertexCount = UINT(mesh.positions.size());
						geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
						geometry.Triangles.IndexBuffer = indices->GetGPUVirtualAddress();
						geometry.Triangles.IndexCount = UINT(mesh.indices.size());
						geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
						D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS input{};
						input.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
						input.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
						input.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
						input.NumDescs = 1;
						input.pGeometryDescs = &geometry;
						D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
						device->GetRaytracingAccelerationStructurePrebuildInfo(&input, &info);
						if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
							continue;
						blas = makeBuffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::RigidMoverBLAS");
						auto scratch = makeBuffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::RigidMoverBLASScratch");
						D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
						build.Inputs = input;
						build.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
						build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
						next->rigidResources.insert(next->rigidResources.end(), { positions, indices, scratch, blas });
						cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
						if (!work.native) {
							const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(blas.get());
							cmd->ResourceBarrier(1, &barrier);
						}
						built.emplace_back(mover.mesh, blas);
					}
				}
				next->rigidResources.push_back(blas);
				D3D12_RAYTRACING_INSTANCE_DESC instance{};
				std::memcpy(instance.Transform, mover.transform.data(), sizeof(instance.Transform));
				instance.InstanceID = UINT(instances.size());
				instance.InstanceMask = mover.mask;
				instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
				// Alpha flags can change without changing the property pointer
				// used in the mesh key. Override an older opaque BLAS in the TLAS.
				if (work.native && mover.partRecords && !mover.partRecords->empty() &&
					(mover.partRecords->front().alphaTest || mover.partRecords->front().material.translucency != 0u))
					instance.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
				instance.AccelerationStructure = blas->GetGPUVirtualAddress();
				instances.push_back(instance);
				if (work.native || work.illumination) {
					if (work.native)
						next->rigidIdentities.push_back(mover.identity);
					auto& surface = next->surfaces.emplace_back(CharacterSurface{ CharacterSurface::Kind::RigidMover, mesh.triangleCount,
						mover.identity, mover.transform });
					surface.partRecords = mover.partRecords;
					surface.renderPositions = mesh.renderPositions;
					surface.renderIndices = mesh.renderIndices;
					surface.renderAttributes = mesh.renderAttributes;
					surface.vertexCount = mesh.vertexCount;
					surface.illumination = mesh.illumination;
					surface.deformationTopology = mesh.deformationTopology;
				}
				next->bounds.Include(CasterBounds::Transform(mesh.localBounds, mover.transform));
				++next->rigidInstances;
			}
			if (work.native) {
				std::ranges::sort(next->rigidIdentities);
				TracyPlot("DX12.Characters.ActorMoverDuplicatesRemoved", int64_t(duplicateMovers));
			}
			if (!next->rigidInstances && !duplicateMovers && !multipleActors) {
				DX::ThrowIfFailed(cmd->Close());
				return;
			}
			// Each new rigid BLAS has independent scratch storage. Order the
			// results together just before consuming them in the combined TLAS.
			if (work.native && !built.empty()) {
				std::vector<D3D12_RESOURCE_BARRIER> readyBottoms;
				readyBottoms.reserve(built.size());
				for (const auto& entry : built)
					readyBottoms.push_back(CD3DX12_RESOURCE_BARRIER::UAV(entry.second.get()));
				cmd->ResourceBarrier(UINT(readyBottoms.size()), readyBottoms.data());
			}
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
			top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
			top.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
			if (work.native)
				top.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
			top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			top.NumDescs = work.capacity + kActorGroupCount;
			if (!next->acceleration || !next->scratch || !next->instance) {
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
				device->GetRaytracingAccelerationStructurePrebuildInfo(&top, &info);
				if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
					throw std::runtime_error("Rigid TLAS unsupported");
				next->acceleration = makeBuffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::RigidMoverTLAS");
				next->allowMoverRefit = work.native && info.UpdateScratchDataSizeInBytes != 0;
				const auto scratchBytes = next->allowMoverRefit ?
					std::max(info.ScratchDataSizeInBytes, info.UpdateScratchDataSizeInBytes) : info.ScratchDataSizeInBytes;
				next->scratch = makeBuffer(scratchBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::RigidMoverTLASScratch");
				next->instance = makeBuffer(uint64_t(work.capacity + kActorGroupCount) * sizeof(instances.front()), D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeLLF::RigidMoverInstance", D3D12_HEAP_TYPE_UPLOAD);
			}
			bool refit = false;
			if (retiredLayout && next->moverInstances.size() == instances.size()) {
				// A slot is writable only after its fence retires and all consumers
				// release it. Never infer unchanged poses from descriptor equality:
				// an actor can update the referenced BLAS at the same address.
				refit = next->allowMoverRefit && next->moverRefits < 16 && built.empty();
				size_t first = instances.size(), dirtyEnd = 0;
				for (size_t i = 0; i < instances.size(); ++i) {
					const auto& before = next->moverInstances[i];
					const auto& after = instances[i];
					if (std::memcmp(&before, &after, sizeof(after)) == 0)
						continue;
					first = std::min(first, i);
					dirtyEnd = i + 1;
					refit &= before.AccelerationStructure == after.AccelerationStructure &&
						before.InstanceID == after.InstanceID && before.InstanceMask == after.InstanceMask &&
						before.Flags == after.Flags;
				}
				if (first < dirtyEnd) {
					Util::NativeUploadMapping mapping(next->instance.get());
					mapping.Write(first * sizeof(instances.front()), instances.data() + first,
						(dirtyEnd - first) * sizeof(instances.front()));
				}
			} else {
				UpdateTable(next->instance.get(), instances);
			}
			top.NumDescs = UINT(instances.size());
			top.InstanceDescs = next->instance->GetGPUVirtualAddress();
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
			build.Inputs = top;
			build.DestAccelerationStructureData = next->acceleration->GetGPUVirtualAddress();
			build.ScratchAccelerationStructureData = next->scratch->GetGPUVirtualAddress();
			if (refit) {
				build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
				build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
			}
			if (work.native) {
				next->moverRefits = refit ? next->moverRefits + 1 : 0;
				next->moverInstances = std::move(instances);
				TracyPlot("DX12.Characters.MoverTLASRefit", int64_t(refit));
			}
			cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
			const auto ready = CD3DX12_RESOURCE_BARRIER::UAV(next->acceleration.get());
			cmd->ResourceBarrier(1, &ready);
			if (work.native)
				next->gpu.Finish(cmd);
			DX::ThrowIfFailed(cmd->Close());
			if (work.canceled.load(std::memory_order_acquire))
				return;
			next->readyFence = work.completion;
			next->readyValue = UINT64_MAX;
			ID3D12CommandList* lists[]{ cmd };
			backend.commandQueue->ExecuteCommandLists(1, lists);
			const auto value = work.signal;
			DX::ThrowIfFailed(backend.commandQueue->Signal(work.completion.get(), value));
			next->readyValue = value;
			for (auto& [mesh, blas] : built) {
				mesh->blas = std::move(blas);
				if (work.native) {
					decltype(mesh->positions){}.swap(mesh->positions);
					decltype(mesh->indices){}.swap(mesh->indices);
				} else {
					mesh->positions.clear();
					mesh->indices.clear();
				}
			}
			work.submitted = true;
		}

		static void RunMoverWork(const std::shared_ptr<MoverWork>& work) noexcept
		{
			try {
				RecordMoverWork(*work);
			} catch (const std::exception& error) {
				try { work->failure = error.what(); } catch (...) {}
			} catch (...) {
				try { work->failure = "Rigid acceleration recording failed"; } catch (...) {}
			}
			{
				std::scoped_lock lock(work->completionMutex);
				work->done.store(true, std::memory_order_release);
			}
			work->submittedEvent.notify_one();
		}

		void PublishMovers(const GraphicsBackend& backend, uint32_t frame, uint32_t scope)
		{
			HarvestMovers(frame, scope);
			if (pendingMovers)
				return;
			if (renderingMetadata && combined && combined->frame == frame && combined->Submitted(frame, scope) &&
				combinedMoversVersion == moverRevision && combinedActorsVersion == actorRevision)
				return;
			const bool hasMovers = moverFrame == frame && moverScope == scope && !movers.empty();
			const auto npc = actorFrames[0] && actorFrames[0]->Submitted(frame, scope) ? actorFrames[0] : nullptr;
			const auto player = actorFrames[1] && actorFrames[1]->Submitted(frame, scope) ? actorFrames[1] : nullptr;
			const auto& secondary = actorFrames[kWorldBodyGroup];
			const auto worldBody = secondary && secondary->Submitted(frame, scope) ? secondary : nullptr;
			const bool multipleActors = (npc && player) || (worldBody && (npc || player));
			if (!hasMovers && !multipleActors) {
				if (renderingMetadata && combined && (combined->rigidInstances || (!npc && combined->actorSource) || (!player && combined->playerSource) || (!worldBody && combined->worldBodySource)))
					combined.reset();
				return;
			}
			// Actor-only TLAS is immutable while its source poses remain unchanged.
			if (renderingMetadata && !hasMovers && combined && !combined->rigidInstances &&
				combined->actorSource == npc && combined->playerSource == player && combined->worldBodySource == worldBody && combined->Submitted(frame, scope))
				return;
			CS_GPU_PASS("DX12::Characters::PublishMovers");
			try {
				if (!Initialize(backend))
					return;
				auto device = backend.d3d12Device.try_as<ID3D12Device5>();
				if (!device || moverCompletion->GetCompletedValue() == UINT64_MAX)
					return;
				for (auto& slot : moverSlots) {
					if (slot && slot->readyValue == UINT64_MAX && !GpuDeviceRemoved(device.get())) {
						const auto rescue = ++nextMoverFence;
						if (SUCCEEDED(backend.commandQueue->Signal(moverCompletion.get(), rescue)))
							slot->readyValue = rescue;
					}
				}
				auto selected = std::ranges::find_if(moverSlots, [](const auto& slot) {
					return !slot || (slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue));
				});
				if (selected == moverSlots.end())
					return;
				auto work = std::make_shared<MoverWork>();
				work->backend = { backend.d3d12Device, backend.commandQueue };
				work->budget = moverBudget;
				work->frame = frame;
				work->scope = scope;
				work->moversVersion = moverRevision;
				work->actorsVersion = actorRevision;
				work->viewEpoch = playerViewEpoch;
				work->native = renderingMetadata;
				work->illumination = illuminationMetadata;
				work->capacity = MoverCapacity();
				work->buildLimit = NewMoverLimit();
				work->npc = npc;
				work->player = player;
				work->worldBody = worldBody;
				work->completion = moverCompletion;
				work->signal = ++nextMoverFence;
				if (hasMovers) {
					work->inputs.reserve(movers.size());
					for (const auto& mover : movers)
						work->inputs.push_back({ mover.mesh->buffers, mover.mesh->partRecords,
							reinterpret_cast<uintptr_t>(mover.mesh->geometry.get()), mover.transform, mover.mask });
				}
				if (renderingMetadata && hasMovers) {
					work->requestedIdentities.reserve(work->inputs.size());
					for (const auto& input : work->inputs)
						work->requestedIdentities.push_back(input.identity);
					std::ranges::sort(work->requestedIdentities);
				}
				work->slotIndex = size_t(selected - moverSlots.begin());
				work->slot = *selected ? std::move(*selected) : std::make_shared<CharacterCasterFrame>();
				if (!renderingMetadata) {
					RunMoverWork(work);
					pendingMovers = std::move(work);
					HarvestMovers(frame, scope);
					return;
				}
				if (auto scheduler = DX12::GetTaskScheduler();
					scheduler && scheduler->TrySubmit(DX12::TaskLane::CharacterPrepare, [work] { RunMoverWork(work); })) {
					pendingMovers = std::move(work);
					return;
				}
				*selected = std::move(work->slot);
				TracyPlot("DX12.Characters.DeferredMoverSubmission", int64_t(1));
			} catch (const std::exception& error) {
				failure = error.what();
			}
		}

		static constexpr uint32_t kMaxMovers = 512, kMaxNewMovers = 8, kMoverRetentionFrames = 300;
		uint32_t NewMoverLimit() const
		{
			return renderingMetadata ? kMaxNewMovers * (DX12::WorkloadBudget().Stage() ? 2u : 4u) : kMaxNewMovers;
		}
		uint32_t MoverCapacity() const { return renderingMetadata ? kMaxMovers * 4u : kMaxMovers; }
		using MeshKey = std::array<uintptr_t, 10>;
		struct RigidMesh
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			std::shared_ptr<RigidBuffers> buffers = std::make_shared<RigidBuffers>();
			std::shared_ptr<const std::vector<CharacterPart>> partRecords;
			uint32_t lastFrame = 0, lastTransformFrame = 0, lastMask = 0, lastSkipFrame = UINT32_MAX;
			Bone lastTransform{}, lastObservedTransform{};
			bool refreshableOwner = false;
			uint32_t lastOwnerValidation = 0, lastObservedMask = 0;
			uint64_t ownerEpoch = 0;
			uintptr_t parentIdentity = 0;
			bool hasTransform = false;
		};
		struct RigidInstance
		{
			std::shared_ptr<RigidMesh> mesh;
			Bone transform;
			uint32_t mask = kDynamicReceiver | kDynamicCaster;
		};
		const bool renderingMetadata;
		const bool illuminationMetadata;
		std::map<MeshKey, std::shared_ptr<RigidMesh>> moverMeshes;
		std::vector<RigidInstance> movers;
		std::array<std::shared_ptr<CharacterCasterFrame>, 4> moverSlots;
		std::shared_ptr<CharacterCasterFrame> combined;
		std::shared_ptr<MoverWork> pendingMovers;
		uint64_t combinedMoversVersion = 0, combinedActorsVersion = 0;
		uint32_t moverScope = 0, newMoverMeshes = 0;
		std::array<float, 3> moverPlayerPosition{};
		bool moverPlayerValid = false;
		GraphicsBackend owner;
		VideoMemoryBudget budget, moverBudget;
		std::array<std::array<std::shared_ptr<CharacterCasterFrame>, 3>, kActorGroupCount> actorSlots;
		std::array<std::shared_ptr<CharacterCasterFrame>, kActorGroupCount> actorFrames;
		std::array<ActorBuildSizing, kActorGroupCount> actorSizing{};
		std::array<InfluenceCache, kActorGroupCount> actorInfluences{};
		std::shared_ptr<ActorWork> pendingActors;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12Fence> completion, moverCompletion;
		uint64_t nextFence = 0, nextMoverFence = 0;
		uint32_t attemptedFrame = UINT32_MAX, attemptedScope = 0, rejectedParts = 0;
		uint32_t attemptedActorFrame = UINT32_MAX, attemptedActorScope = 0;
		uint32_t moverFrame = UINT32_MAX, refreshedMoverFrame = UINT32_MAX;
		uint64_t moverRevision = 0, attemptedMoverRevision = 0;
		uint64_t actorRevision = 0, attemptedActorRevision = 0, playerViewEpoch = 0;
		bool firstPersonView = false;
		std::unordered_set<const RE::BSGeometry*> seenMovers;
		std::string failure;
	};
}

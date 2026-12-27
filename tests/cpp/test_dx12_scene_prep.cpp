#include "Features/DX12/DX12MeshKey.h"
#include "Features/DX12/IlluminationCapture.h"
#include "Features/DX12/IlluminationCoverage.h"
#include "Features/DX12/IlluminationMaterialPolicy.h"
#include "Features/DX12/IlluminationMip.h"
#include "Features/DX12/IlluminationMotionData.h"
#include "Features/DX12/IlluminationVegetationPolicy.h"
#include "Features/DX12/NativeCasterSource.h"
#include "Features/DX12/ReferencePlacement.h"
#include "Features/DX12/ScenePrepMath.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <vector>

using Catch::Approx;

namespace
{
	struct DiffuseSource
	{
		DirectX::Blob dds;
		size_t bytesRead = 0;
		DX12::IlluminationTexture tile;

		bool Read(size_t truncated = 0, DX12::IlluminationCrop crop = {})
		{
			const size_t length = dds.GetBufferSize() - truncated;
			bytesRead = 0;
			const auto read = [&](size_t offset, std::span<uint8_t> data) {
				if (offset > length || data.size() > length - offset)
					return false;
				std::memcpy(data.data(), static_cast<uint8_t*>(dds.GetBufferPointer()) + offset, data.size());
				bytesRead += data.size();
				return true;
			};
			return DX12::ReadIlluminationMip(length, read, tile, crop);
		}
	};
}

TEST_CASE("Illumination reads only the reflection mip and averages albedo in linear space", "[dx12][scene-prep]")
{
	using namespace DirectX;
	DiffuseSource source;
	ScratchImage image;
	constexpr auto side = DX12::IlluminationTexture::kSide;
	REQUIRE(SUCCEEDED(image.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, side * 2, side * 2, 1, 2)));
	std::memset(image.GetPixels(), 0, image.GetPixelsSize());
	const auto* low = image.GetImage(1, 0, 0);
	REQUIRE(low);
	for (size_t y = 0; y < side; ++y)
		for (size_t x = 0; x < side; ++x) {
			const uint32_t color = x < side / 2 ? 0xFF0080FF : 0xFFFF8000;
			std::memcpy(low->pixels + y * low->rowPitch + x * sizeof(color), &color, sizeof(color));
		}
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DDS_FLAGS_FORCE_DX10_EXT, source.dds)));
	REQUIRE(source.Read());
	CHECK(source.bytesRead == NativeTextures::kDDSMaximumHeaderBytes + low->slicePitch);
	CHECK(source.tile.valid);
	CHECK(source.tile.pixels.front() == 0xFF0080FF);
	CHECK(source.tile.pixels.back() == 0xFFFF8000);
	CHECK(source.tile.average.x == Approx(0.5f));
	CHECK(source.tile.average.y == Approx(0.21586f).margin(0.0001f));
	CHECK(source.tile.average.z == Approx(0.5f));
	CHECK_FALSE(source.Read(1));
	CHECK_FALSE(source.tile.valid);
}

TEST_CASE("Illumination decodes legacy BC1 diffuse blocks and rejects truncated headers", "[dx12][scene-prep]")
{
	using namespace DirectX;
	DiffuseSource source;
	std::array<uint8_t, 8> red{ 0, 0xF8 };
	Image image{ 4, 4, DXGI_FORMAT_BC1_UNORM, red.size(), red.size(), red.data() };
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image, DDS_FLAGS_NONE, source.dds)));
	REQUIRE(source.Read());
	CHECK(source.bytesRead == NativeTextures::kDDSMinimumHeaderBytes + red.size());
	CHECK(source.tile.pixels.back() == 0xFF0000FF);
	CHECK(source.tile.average.x == Approx(1.0f));
	CHECK(source.tile.average.y == 0.0f);
	CHECK_FALSE(source.Read(red.size() + 1));
}

TEST_CASE("Tree LOD samples its own diffuse and alpha rectangle at tile resolution", "[dx12][scene-prep]")
{
	using namespace DirectX;
	constexpr size_t side = DX12::IlluminationTexture::kSide;
	DiffuseSource source;
	ScratchImage image;
	REQUIRE(SUCCEEDED(image.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, side * 4, side * 4, 1, 3)));
	std::memset(image.GetPixels(), 0, image.GetPixelsSize());
	const auto* first = image.GetImage(0, 0, 0);
	REQUIRE(first);
	const uint32_t leaf = 0x8100ff00;
	for (size_t y = side; y < side * 2; ++y)
		for (size_t x = side * 2; x < side * 3; ++x)
			std::memcpy(first->pixels + y * first->rowPitch + x * sizeof(leaf), &leaf, sizeof(leaf));
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DDS_FLAGS_NONE, source.dds)));
	const auto key = DX12::IlluminationCropKey("trees.dds", 0.5f, 0.25f, 0.75f, 0.5f);
	DX12::IlluminationCrop crop;
	std::string_view path = key;
	REQUIRE(crop.Parse(path));
	CHECK(path == "trees.dds");
	REQUIRE(source.Read(0, crop));
	CHECK(source.tile.pixels.front() == leaf);
	CHECK(source.tile.pixels.back() == leaf);
	CHECK(source.tile.average.y == Approx(1.0f));
	CHECK(DX12::IlluminationCropKey("trees.dds", 0, 1, 1, 0).empty());
	path = "trees.dds|invalid";
	CHECK_FALSE(crop.Parse(path));
}

TEST_CASE("Illumination rejects texture arrays before reading texels", "[dx12][scene-prep]")
{
	using namespace DirectX;
	DiffuseSource source;
	ScratchImage image;
	REQUIRE(SUCCEEDED(image.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 2, 1)));
	std::memset(image.GetPixels(), 0, image.GetPixelsSize());
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DDS_FLAGS_FORCE_DX10_EXT, source.dds)));
	CHECK_FALSE(source.Read());
	CHECK(source.bytesRead == NativeTextures::kDDSMaximumHeaderBytes);
}

TEST_CASE("Illumination samples bounded rows of a single-level BGRA diffuse", "[dx12][scene-prep]")
{
	using namespace DirectX;
	DiffuseSource source;
	constexpr size_t side = DX12::IlluminationTexture::kSide;
	ScratchImage image;
	REQUIRE(SUCCEEDED(image.Initialize2D(DXGI_FORMAT_B8G8R8A8_UNORM, side, side * 8, 1, 1)));
	std::memset(image.GetPixels(), 0, image.GetPixelsSize());
	for (size_t y = 0; y < side * 8; ++y) {
		auto* row = image.GetPixels() + y * image.GetImage(0, 0, 0)->rowPitch;
		for (size_t x = 0; x < side; ++x)
			row[x * 4 + 2] = uint8_t(y);
	}
	REQUIRE(SUCCEEDED(SaveToDDSMemory(*image.GetImage(0, 0, 0), DDS_FLAGS_NONE, source.dds)));
	REQUIRE(source.Read());
	CHECK(source.bytesRead <= NativeTextures::kDDSMaximumHeaderBytes + side * side * 4);
	CHECK(source.tile.pixels.front() == 4);
	CHECK(source.tile.pixels.back() == 252);
}

TEST_CASE("Illumination distinguishes winter textures from unrelated item names", "[dx12][scene-prep]")
{
	using DX12::IlluminationSurface;
	CHECK(IlluminationSurface(R"(Textures\Landscape\Glaciers\Wall01.dds)") == DX12::kIlluminationIce);
	CHECK(IlluminationSurface("textures/landscape/ICE01.dds") == DX12::kIlluminationIce);
	CHECK(IlluminationSurface("textures/Dungeons/IceCaves/Wall.dds") == DX12::kIlluminationIce);
	CHECK(IlluminationSurface("landscape/Snow01.dds") == DX12::kIlluminationSnow);
	CHECK(IlluminationSurface("snow/banks.dds") == DX12::kIlluminationSnow);
	CHECK(IlluminationSurface("textures/armor/iceplate.dds") == 0);
	CHECK(IlluminationSurface("textures/plants/snowberries.dds") == 0);
	CHECK(IlluminationSurface("textures/landscape/rock.dds") == 0);
	CHECK(IlluminationSurface("") == 0);
}

TEST_CASE("Preparation bounds retain unknown coverage and honor tile edges", "[dx12][scene-prep]")
{
	DX12::PreparationBounds bounds;
	CHECK(bounds.MayOverlap(50, 50, 4096));
	CHECK_FALSE(bounds.IncludeSphere(0, 0, 0));
	REQUIRE(bounds.IncludeSphere(-4096, -4096, 128));
	CHECK(bounds.MayOverlap(-2, -2, 4096));
	CHECK(bounds.MayOverlap(-1, -1, 4096));
	CHECK_FALSE(bounds.MayOverlap(0, 0, 4096));
	bounds.Include(65536, 65536);
	CHECK(bounds.MayOverlap(16, 16, 4096));
}

TEST_CASE("ResolveMeshLODSlice handles progressive and single-level LOD counts", "[dx12][scene-prep]")
{
	using DX12::ResolveMeshLODSlice;

	const std::array<uint32_t, 3> counts{ 4u, 2u, 1u };
	const auto progressive = ResolveMeshLODSlice(0x02u, counts, 7u);
	REQUIRE(progressive);
	CHECK(progressive->first == 0u);
	CHECK(progressive->second == 21u);

	const auto singleLod0 = ResolveMeshLODSlice(0x82u, counts, 7u);
	REQUIRE(singleLod0);
	CHECK(singleLod0->first == 0u);
	CHECK(singleLod0->second == 12u);

	const std::array<uint32_t, 3> missingLod0{ 0u, 3u, 1u };
	const auto singleLod1 = ResolveMeshLODSlice(0x81u, missingLod0, 4u);
	REQUIRE(singleLod1);
	CHECK(singleLod1->first == 0u);
	CHECK(singleLod1->second == 9u);

	CHECK_FALSE(ResolveMeshLODSlice(0x83u, missingLod0, 4u));
	CHECK_FALSE(ResolveMeshLODSlice(0x82u, std::array<uint32_t, 3>{ 0u, 2u, 5u }, 4u));
	CHECK_FALSE(ResolveMeshLODSlice(0x00u, std::array<uint32_t, 3>{ 0u, 0u, 0u }, 0u));
}

TEST_CASE("DecodeRawMeshBuffers unpacks strided vertices and validates indices", "[dx12][scene-prep]")
{
	using DX12::DecodeRawMeshBuffers;

	constexpr uint32_t kStride = 36u;
	std::vector<uint8_t> rawVerts(3u * kStride, 0xCCu);
	const std::array<float3, 3> expectedPos{
		float3{ 1.0f, 2.0f, 3.0f },
		float3{ -4.0f, 5.5f, 6.0f },
		float3{ 7.0f, -8.0f, 9.25f }
	};
	for (size_t i = 0; i < expectedPos.size(); ++i)
		std::memcpy(rawVerts.data() + i * kStride, &expectedPos[i], sizeof(float3));

	const std::array<uint16_t, 6> rawIndices{ 0, 1, 2, 2, 1, 0 };
	std::vector<float3> positions;
	std::vector<uint32_t> indices;

	REQUIRE(DecodeRawMeshBuffers(rawVerts.data(), 3u, kStride, rawIndices.data(), 3u, 3u, positions, indices));
	REQUIRE(positions.size() == 3u);
	CHECK(positions[0].x == 1.0f);
	CHECK(positions[1].y == 5.5f);
	CHECK(positions[2].z == 9.25f);
	CHECK(indices == std::vector<uint32_t>{ 2u, 1u, 0u });

	const std::array<uint16_t, 3> badIndices{ 0, 3, 1 };
	CHECK_FALSE(DecodeRawMeshBuffers(rawVerts.data(), 3u, kStride, badIndices.data(), 0u, 3u, positions, indices));
	CHECK_FALSE(DecodeRawMeshBuffers(rawVerts.data(), 3u, 12u, rawIndices.data(), 0u, 3u, positions, indices));
	CHECK_FALSE(DecodeRawMeshBuffers(rawVerts.data(), 3u, kStride, rawIndices.data(), 0u, 4u, positions, indices));

	const float nanVal = std::numeric_limits<float>::quiet_NaN();
	std::memcpy(rawVerts.data() + kStride + 4, &nanVal, sizeof(float));
	CHECK_FALSE(DecodeRawMeshBuffers(rawVerts.data(), 3u, kStride, rawIndices.data(), 0u, 3u, positions, indices));
}

TEST_CASE("Affine placement, composition, and 3x4 inversion checks match NiTransform", "[dx12][scene-prep]")
{
	using DX12::ComposeAffine;
	using DX12::IsInvertibleTransform3x4;
	using DX12::PlacementFromEulerXYZ;
	using DX12::TransformToRows3x4;

	constexpr float kHalfPi = std::numbers::pi_v<float> * 0.5f;
	const auto parent = PlacementFromEulerXYZ({ 100.0f, 200.0f, 300.0f }, { 0.0f, 0.0f, kHalfPi }, 2.0f);
	REQUIRE(parent);

	const auto child = PlacementFromEulerXYZ({ 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, 0.5f);
	REQUIRE(child);

	const auto combined = ComposeAffine(*parent, *child);
	const auto rows = TransformToRows3x4(combined);
	CHECK(IsInvertibleTransform3x4(rows));
	CHECK(rows[0] == Approx(0.0f).margin(1e-5f));
	CHECK(rows[1] == Approx(1.0f).margin(1e-5f));
	CHECK(rows[4] == Approx(-1.0f).margin(1e-5f));
	CHECK(rows[5] == Approx(0.0f).margin(1e-5f));
	CHECK(rows[10] == Approx(1.0f).margin(1e-5f));
	CHECK(rows[3] == Approx(100.0f).margin(1e-4f));
	CHECK(rows[7] == Approx(198.0f).margin(1e-4f));
	CHECK(rows[11] == Approx(300.0f).margin(1e-4f));

	CHECK_FALSE(PlacementFromEulerXYZ({ 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, 0.0f));
	CHECK_FALSE(PlacementFromEulerXYZ({ std::numeric_limits<float>::infinity(), 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, 1.0f));

	std::array<float, 12> singular{};
	CHECK_FALSE(IsInvertibleTransform3x4(singular));
}

TEST_CASE("NormalizeNifPath enforces meshes prefix and rejects traversal", "[dx12][scene-prep]")
{
	using DX12::NormalizeNifPath;

	CHECK(NormalizeNifPath("  Architecture/Whiterun/Tower.nif  ") == "meshes\\Architecture\\Whiterun\\Tower.nif");
	CHECK(NormalizeNifPath("MeShEs\\Clutter\\Pot01.NIF") == "meshes\\Clutter\\Pot01.NIF");

	CHECK_FALSE(NormalizeNifPath(""));
	CHECK_FALSE(NormalizeNifPath("meshes\\..\\secret.nif"));
	CHECK_FALSE(NormalizeNifPath("meshes\\.\\pot.nif"));
	CHECK_FALSE(NormalizeNifPath("meshes\\\\pot.nif"));
	CHECK_FALSE(NormalizeNifPath("\\meshes\\pot.nif"));
	CHECK_FALSE(NormalizeNifPath("C:\\meshes\\pot.nif"));
	CHECK_FALSE(NormalizeNifPath("meshes\\pot.dds"));
	CHECK_FALSE(NormalizeNifPath("meshes\\bad\npath.nif"));
	CHECK_FALSE(NormalizeNifPath("meshes\\" + std::string(260, 'a') + ".nif"));
}

TEST_CASE("Subcell overlap, cell windows, and shape identities handle negative tiles", "[dx12][scene-prep]")
{
	using DX12::InCandidateHaloXY;
	using DX12::InsideSubcellXY;
	using DX12::MakeShapeIdentity;
	using DX12::OverlapsSubcellXY;
	using DX12::SubcellExteriorCellWindow;

	CHECK(InsideSubcellXY(0.0, 0.0, 0, 0, 4096));
	CHECK_FALSE(InsideSubcellXY(4096.0, 0.0, 0, 0, 4096));
	CHECK(InsideSubcellXY(-1.0, -4096.0, -1, -1, 4096));
	CHECK(InCandidateHaloXY(-8192.0, 12287.0, 0, 0, 4096, 2));
	CHECK_FALSE(InCandidateHaloXY(-8193.0, 0.0, 0, 0, 4096, 2));

	const std::array<float, 12> crossingTransform{
		1.0f, 0.0f, 0.0f, -10.0f,
		0.0f, 1.0f, 0.0f, 100.0f,
		0.0f, 0.0f, 1.0f, 0.0f
	};
	const std::vector<float3> meshVerts{ { -5.0f, 0.0f, 0.0f }, { 25.0f, 10.0f, 0.0f } };
	const auto overlaps = OverlapsSubcellXY(meshVerts, crossingTransform, 0, 0, 4096);
	REQUIRE(overlaps);
	CHECK(*overlaps);

	const std::array<float, 12> farTransform{
		1.0f, 0.0f, 0.0f, -100.0f,
		0.0f, 1.0f, 0.0f, 100.0f,
		0.0f, 0.0f, 1.0f, 0.0f
	};
	const auto disjoint = OverlapsSubcellXY(meshVerts, farTransform, 0, 0, 4096);
	REQUIRE(disjoint);
	CHECK_FALSE(*disjoint);

	const std::vector<float3> badVerts{ { std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f } };
	CHECK_FALSE(OverlapsSubcellXY(badVerts, crossingTransform, 0, 0, 4096));

	const auto w4k = SubcellExteriorCellWindow(1, -2, 4096, 1);
	CHECK(w4k.minCellX == 0);
	CHECK(w4k.maxCellX == 2);
	CHECK(w4k.minCellY == -3);
	CHECK(w4k.maxCellY == -1);

	const auto w8k = SubcellExteriorCellWindow(0, 0, 8192, 0);
	CHECK(w8k.minCellX == 0);
	CHECK(w8k.maxCellX == 1);
	CHECK(w8k.minCellY == 0);
	CHECK(w8k.maxCellY == 1);

	const uint64_t id0 = MakeShapeIdentity(0x00012345u, 0u);
	const uint64_t id1 = MakeShapeIdentity(0x00012345u, 1u);
	const uint64_t id2 = MakeShapeIdentity(0x00012346u, 0u);
	CHECK(id0 == 0xd2e016da316f1915ull);
	CHECK(id0 != id1);
	CHECK(id0 != id2);
}

TEST_CASE("FNV identity hashing preserves byte order", "[dx12][scene-prep]")
{
	uint64_t hash = Util::kFnv1a64Basis;
	Util::AppendFnv1a64LittleEndian(hash, uint32_t{ 0x12345678 });
	CHECK(hash == 0xcccfd053e47c3365ull);
	uint64_t bytes = Util::kFnv1a64Basis;
	for (const uint8_t byte : { 0x78, 0x56, 0x34, 0x12 })
		Util::AppendFnv1a64Byte(bytes, byte);
	CHECK(hash == bytes);
	CHECK(Util::Fnv1a64("hello") == 0xa430d84680aabd0bull);
	CHECK(Util::Fnv1a64("llo", Util::Fnv1a64("he")) == Util::Fnv1a64("hello"));
}

TEST_CASE("Native caster source requires matching mesh and transform", "[dx12][shadow]")
{
	DX12::CasterSource source{ 1, 2, 3, 12, 18, 16, 0 };
	std::array<float, 12> transform{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
	CHECK(DX12::SameCasterSource(source, source, transform, transform));
	auto changed = source;
	changed.indices = 4;
	CHECK_FALSE(DX12::SameCasterSource(source, changed, transform, transform));
	changed = source;
	changed.firstIndex = 3;
	CHECK_FALSE(DX12::SameCasterSource(changed, changed, transform, transform));
	auto moved = transform;
	moved[3] = 0.25f;
	CHECK_FALSE(DX12::SameCasterSource(source, source, transform, moved));
	CHECK_FALSE(DX12::SameCasterSource({}, source, transform, transform));
}

TEST_CASE("Meshes share a content key only when vertices and indices match", "[dx12][acceleration]")
{
	const std::array<float, 9> positions{ 0, 0, 0, 1, 0, 0, 0, 1, 0 };
	const std::array<uint32_t, 3> indices{ 0, 1, 2 }, flipped{ 0, 2, 1 };
	const auto key = [](const std::array<float, 9>& p, const std::array<uint32_t, 3>& i) {
		return DX12::MeshKey(std::as_bytes(std::span(p)), std::as_bytes(std::span(i)));
	};
	const auto copy = positions;
	auto moved = positions;
	moved[3] = 2;

	CHECK(key(positions, indices) == key(copy, indices));
	CHECK_FALSE(key(positions, indices) == key(positions, flipped));
	CHECK_FALSE(key(positions, indices) == key(moved, indices));
}

TEST_CASE("Placement sweep resumes across runtime, resident and predictive groups", "[dx12][scene-prep]")
{
	struct Shape
	{
		DX12::ReferencePlacement source;
	};
	struct Observation
	{
		const Shape* shape;
	};
	struct Tile
	{
		std::vector<const Shape*> shapes;
		std::shared_ptr<const std::vector<Shape>> alphaInputs{};
		size_t alphaCursor = 0;
	};
	struct Grid
	{
		std::vector<Observation> runtimeShapes;
		std::array<std::shared_ptr<Tile>, 2> resident;
		std::array<std::shared_ptr<Tile>, 1> predictiveResident;
	};

	const Shape a{ { 1, { 1.0f } } }, b{ { 2, { 2.0f } } }, c{ { 3, { 3.0f } } }, none{};
	Grid grid{};
	grid.runtimeShapes = { { &a }, { &a } };
	grid.resident[1] = std::make_shared<Tile>(Tile{ { &none, nullptr, &b } });
	grid.predictiveResident[0] = std::make_shared<Tile>(Tile{ { &c } });
	std::vector<uint32_t> visited;
	DX12::PlacementCursor cursor;
	const auto sweep = [&](size_t shapes, size_t visits) {
		visited.clear();
		DX12::SweepPlacements(cursor, grid, shapes, visits, [&](const DX12::ReferencePlacement& placement) {
			visited.push_back(placement.formID);
		});
	};
	sweep(64, 64);
	CHECK(visited == std::vector<uint32_t>{ 1, 2, 3 });
	sweep(64, 2);
	CHECK(visited == std::vector<uint32_t>{ 1, 2 });
	sweep(64, 2);
	CHECK(visited == std::vector<uint32_t>{ 3, 1 });
	sweep(1, 1);
	CHECK(visited == std::vector<uint32_t>{ 2 });
	cursor = { 99, 99 };
	sweep(2, 64);
	CHECK(visited == std::vector<uint32_t>{ 1 });
	sweep(2, 64);
	CHECK(visited.empty());
	grid.resident[1].reset();
	sweep(64, 64);
	CHECK(visited == std::vector<uint32_t>{ 3, 1 });
	grid.predictiveResident[0]->alphaInputs = std::make_shared<const std::vector<Shape>>(std::vector{ a, b });
	grid.predictiveResident[0]->alphaCursor = 1;
	cursor = { 3, 0 };
	sweep(1, 1);
	CHECK(visited == std::vector<uint32_t>{ 3 });
	sweep(1, 1);
	CHECK(visited == std::vector<uint32_t>{ 2 });
	grid = {};
	sweep(64, 64);
	CHECK(visited.empty());
}

TEST_CASE("Placement revalidation tolerates drift without weakening eviction identity", "[dx12][scene-prep]")
{
	const DX12::ReferencePlacement captured{ 1, { 1, 2, 3, 4, 5, 6, 7 } };
	for (size_t i = 0; i < captured.pose.size(); ++i) {
		auto moved = captured;
		moved.pose[i] = std::nextafter(moved.pose[i], std::numeric_limits<float>::infinity());
		CHECK(moved != captured);
		CHECK(captured.MatchesPose(moved));
		moved.pose[i] += 1.0f;
		CHECK_FALSE(captured.MatchesPose(moved));
		moved.pose[i] = std::numeric_limits<float>::quiet_NaN();
		CHECK_FALSE(captured.MatchesPose(moved));
	}
	auto other = captured;
	++other.formID;
	CHECK_FALSE(captured.MatchesPose(other));
}

TEST_CASE("Switch paths reject inactive, missing and replaced branches", "[dx12][scene-prep]")
{
	const DX12::SwitchStep node{ 0, false }, selected{ 1, true };
	CHECK(node.Matches(2, std::nullopt));
	CHECK_FALSE(node.Matches(2, 0));
	CHECK(selected.Matches(2, 1));
	CHECK_FALSE(selected.Matches(2, 0));
	CHECK_FALSE(selected.Matches(2, -1));
	CHECK_FALSE(selected.Matches(1, 1));
	CHECK_FALSE(selected.Matches(2, std::nullopt));

	const DX12::ReferencePlacement base{ 1, {} };
	const auto branch = base.WithSwitchPath(std::make_shared<const std::vector<DX12::SwitchStep>>(
		std::vector{ node, selected }));
	CHECK(base.MatchesPose(branch));
	CHECK(base != branch);
	CHECK(branch == base.WithSwitchPath(branch.switchPath));
	CHECK(branch == base.WithSwitchPath(std::make_shared<const std::vector<DX12::SwitchStep>>(*branch.switchPath)));
	CHECK(branch != base.WithSwitchPath(std::make_shared<const std::vector<DX12::SwitchStep>>(
						std::vector{ node, DX12::SwitchStep{ 0, true } })));
}

TEST_CASE("Illumination UVs include texture transforms and distinguish BLAS variants", "[dx12][scene-prep]")
{
	using namespace DirectX::PackedVector;
	constexpr uint32_t stride = sizeof(uint32_t) * 2;
	const std::array<uint16_t, 4> vertex{ 0, 0, XMConvertFloatToHalf(0.5f), XMConvertFloatToHalf(-1.f) };
	std::array<uint8_t, stride> bytes{};
	std::memcpy(bytes.data(), vertex.data(), sizeof(vertex));
	DX12::IlluminationSource source;
	source.material.path = "textures/test.dds";
	source.uvOffset = sizeof(uint32_t);
	source.scale = { 2, 3 };
	source.offset = { 1, 2 };
	const auto capture = source.Decode(bytes, stride);
	REQUIRE(capture->packedUVs.size() == 1);
	REQUIRE(capture->parts.size() == 1);
	CHECK(capture->parts.front().hasUV);
	CHECK(XMConvertHalfToFloat(uint16_t(capture->packedUVs[0])) == 2);
	CHECK(XMConvertHalfToFloat(uint16_t(capture->packedUVs[0] >> 16)) == -1);
	CHECK(capture->uvKey != 0);
	CHECK(capture->uvKey == source.Decode(bytes, stride)->uvKey);
	source.offset.x += 1;
	CHECK(capture->uvKey != source.Decode(bytes, stride)->uvKey);
	CHECK(source.Decode(bytes, stride, true)->uvKey == 0);
	CHECK(source.Decode(bytes, 0)->packedUVs.empty());
	CHECK(source.Decode(bytes, stride - 1)->packedUVs.empty());
	source.scale = { 1, 1 };
	source.offset = { 0, 0 };
	CHECK(source.Decode(bytes, stride, true)->packedUVs.front() == DX12::PackHitUV({ 0.5f, -1.f }));
	const auto nonFinite = XMConvertFloatToHalf(std::numeric_limits<float>::infinity());
	std::memcpy(bytes.data() + source.uvOffset, &nonFinite, sizeof(nonFinite));
	CHECK_FALSE(source.Decode(bytes, stride)->parts.front().hasUV);
	source.uvOffset = UINT32_MAX;
	const auto unmapped = source.Decode(bytes, stride);
	CHECK(unmapped->packedUVs.empty());
	CHECK_FALSE(unmapped->parts.front().hasUV);
	CHECK(unmapped->parts.front().path == source.material.path);
}

TEST_CASE("Illumination merges actor parts in primitive order across missing UVs", "[dx12][scene-prep]")
{
	DX12::IlluminationCapture actor, body, armor;
	body.parts.emplace_back().path = "body.dds";
	armor.parts.emplace_back().path = "armor.dds";
	armor.parts.front().hasUV = true;
	armor.packedUVs = { DX12::PackHitUV({ 1, 1 }), DX12::PackHitUV({ 1, 0 }), DX12::PackHitUV({ 0, 1 }) };
	actor.Append(std::move(body), 0, 0, 4);
	actor.Append(std::move(armor), 2, 4, 3);
	REQUIRE(actor.parts.size() == 2);
	REQUIRE(actor.packedUVs.size() == 7);
	CHECK(actor.parts[0].firstTriangle == 0);
	CHECK_FALSE(actor.parts[0].hasUV);
	CHECK(actor.parts[1].firstTriangle == 2);
	CHECK(actor.parts[1].path == "armor.dds");
	CHECK(actor.parts[1].hasUV);
	CHECK(actor.packedUVs[4] == DX12::PackHitUV({ 1, 1 }));
	CHECK(actor.packedUVs[5] == DX12::PackHitUV({ 1, 0 }));
}

TEST_CASE("Secondary world coverage never changes camera or shadow masks", "[dx12][scene-prep]")
{
	using namespace DX12Native;
	for (bool prepared : { false, true }) {
		for (bool receiver : { false, true }) {
			for (bool caster : { false, true }) {
				const auto baseline = StaticGeometryMask(prepared, receiver, caster, false);
				const auto extended = StaticGeometryMask(prepared, receiver, caster, true);
				CHECK((extended & (kStaticReceivers | kAllCasters | kStaticWeatherOccluder)) == baseline);
				CHECK((extended & kIlluminationGeometry) == extended);
				CHECK(extended == (receiver || caster ? baseline : kIlluminationReceiver));
			}
		}
	}
}

TEST_CASE("Secondary receivers leave shadows, landscape paint and blend-only effects independent", "[dx12][scene-prep]")
{
	using namespace DX12Native;
	using enum GeometryRejection;
	const auto caster = WithIlluminationCoverage({ false, true, None }, true);
	CHECK(caster.caster);
	CHECK_FALSE(caster.receiver);
	CHECK_FALSE(caster.illuminationOnly);
	for (bool terrain : { false, true }) {
		const auto extra = WithIlluminationCoverage({ false, false, NonSolid }, terrain);
		CHECK(extra.illuminationOnly);
		CHECK_FALSE(extra.receiver);
		CHECK_FALSE(extra.caster);
		for (auto reason : { Hidden, NonLighting, VisualEffect, Billboard })
			CHECK_FALSE(bool(WithIlluminationCoverage({ false, false, reason }, terrain)));
		for (auto reason : { Blended, UnbakedAlpha })
			CHECK(WithIlluminationCoverage({ false, false, reason }, terrain).illuminationOnly == terrain);
	}
}

TEST_CASE("Foliage uses valid world texture paths after separating tree atlas coordinates", "[dx12][scene-prep]")
{
	for (const auto* name : { R"(Textures\Terrain\Tamriel\Trees\TamrielTreeLOD.DDS)", "Landscape/Grass/Tundra.dds", "Trees/PineBranches.dds" }) {
		const auto texture = Util::NormalizeTexturePath(name);
		const auto key = DX12::IlluminationCropKey(texture, 0, 0, 0.25f, 0.5f);
		std::string_view path = key;
		DX12::IlluminationCrop crop;
		REQUIRE(crop.Parse(path));
		CHECK(path == texture);
		CHECK(Util::IsValidTexturePath(path));
		CHECK(NativeTextures::WorldDDS(path));
	}
}

TEST_CASE("Supplemental foliage uses texture alpha without acquiring a shadow or camera role", "[dx12][scene-prep]")
{
	using namespace DX12Native;
	using enum GeometryRejection;
	const auto foliage = WithIlluminationCoverage({ false, false, UnbakedAlpha }, false, true);
	CHECK(foliage.illuminationOnly);
	CHECK_FALSE(foliage.receiver);
	CHECK_FALSE(foliage.caster);
	CHECK(StaticGeometryMask(true, foliage.receiver, foliage.caster, foliage.illuminationOnly) == kIlluminationReceiver);
	const auto baked = WithIlluminationCoverage({ true, true, None }, false, true);
	CHECK(baked.receiver);
	CHECK(baked.caster);
	CHECK_FALSE(baked.illuminationOnly);
	for (auto reason : { Hidden, NonLighting, VisualEffect, Blended, Billboard })
		CHECK_FALSE(bool(WithIlluminationCoverage({ false, false, reason }, false, true)));

	CHECK(IlluminationAlphaCutoff(127, 1, true) == 128);
	CHECK(IlluminationAlphaCutoff(127, 1, false) == 127);
	CHECK(IlluminationAlphaCutoff(127, 0.5f, false) == 254);
	CHECK(IlluminationAlphaCutoff(0, 1, false) == 1);
	CHECK(IlluminationAlphaCutoff(255, 1, true) > 255);
	CHECK(IlluminationAlphaCutoff(127, 0, false) > 255);
	CHECK(IlluminationAlphaCutoff(127, std::numeric_limits<float>::quiet_NaN(), false) > 255);

	DX12::IlluminationSource source;
	source.material.path = "textures/trees/needles.dds";
	source.uvOffset = 0;
	const std::array<uint8_t, 4> vertex{};
	CHECK_FALSE(source.Decode(vertex, sizeof(vertex))->HasCutout());
	source.material.alphaCutoff = 96;
	const auto valid = source.Decode(vertex, sizeof(vertex));
	REQUIRE(valid->HasCutout());
	CHECK(valid->parts.front().alphaCutoff == 96);
	CHECK(valid->parts.front().hasUV);
	source.uvOffset = UINT32_MAX;
	const auto unmapped = source.Decode(vertex, sizeof(vertex));
	CHECK(unmapped->HasCutout());
	CHECK_FALSE(unmapped->parts.front().hasUV);
}

TEST_CASE("LOD coverage packs active ranges without filling disabled terrain or reading past the mesh", "[dx12][scene-prep]")
{
	using namespace DX12Native;
	std::vector<IlluminationSlice> slices;
	REQUIRE(AddIlluminationSegment(slices, 8, true, false, 0, 2));
	REQUIRE(AddIlluminationSegment(slices, 8, true, false, 6, 1));
	REQUIRE(AddIlluminationSegment(slices, 8, false, false, 9, 3));
	REQUIRE(AddIlluminationSegment(slices, 8, true, false, 18, 2));
	REQUIRE(slices.size() == 2);
	CHECK(slices.front().first == 0);
	CHECK(slices.front().count == 9);
	CHECK(slices.back().first == 18);
	CHECK(slices.back().count == 6);
	CHECK_FALSE(AddIlluminationSegment(slices, 8, true, false, 18, 3));
	CHECK_FALSE(AddIlluminationSegment(slices, 8, true, false, 1, 1));
	CHECK_FALSE(AddIlluminationSegment(slices, 8, true, false, 3, UINT32_MAX));
	slices.clear();
	REQUIRE(AddIlluminationSegment(slices, 8, true, true, 18, 2));
	REQUIRE(slices.size() == 1);
	CHECK(slices.front().first == 0);
	CHECK(slices.front().count == 24);
}

TEST_CASE("Terrain selects the dominant available paint layer while retaining packed UVs", "[dx12][scene-prep]")
{
	DX12::IlluminationSource source;
	source.uvOffset = 16;
	auto layers = std::make_shared<DX12::IlluminationLandscape>();
	layers->weightOffset = 20;
	layers->paths[0] = "landscape/rock.dds";
	layers->paths[5] = "landscape/snow.dds";
	source.landscape = layers;
	constexpr uint32_t stride = 28;
	std::array<uint8_t, stride * 3> bytes{};
	for (uint32_t i = 0; i < 3; ++i) {
		const auto uv = DX12::PackHitUV({ 1, 0.5f });
		std::memcpy(bytes.data() + i * stride + source.uvOffset, &uv, sizeof(uv));
		bytes[i * stride + layers->weightOffset + (i ? 5 : 0)] = 255;
	}
	const auto capture = source.Decode(bytes, stride);
	REQUIRE(capture->parts.size() == 1);
	CHECK(capture->parts[0].path == layers->paths[5]);
	CHECK(capture->parts[0].flags == DX12::kIlluminationSnow);
	REQUIRE(capture->packedUVs.size() == 3);
	CHECK(capture->packedUVs.front() == DX12::PackHitUV({ 1, 0.5f }));
	CHECK(layers->Dominant(bytes, 0) == layers->paths[0]);
	CHECK(layers->Dominant(bytes, stride - 1) == layers->paths[0]);
	layers->paths[5].clear();
	CHECK(layers->Dominant(bytes, stride) == layers->paths[0]);
}

TEST_CASE("Grass placements decode the engine half layout and scale mask", "[dx12][scene-prep]")
{
	using namespace DX12Native;
	using DirectX::PackedVector::XMConvertFloatToHalf;
	std::array<uint16_t, 16> halves{};
	halves[0] = XMConvertFloatToHalf(4);
	halves[1] = XMConvertFloatToHalf(-2);
	halves[2] = XMConvertFloatToHalf(6);
	halves[5] = XMConvertFloatToHalf(-1);
	halves[8] = halves[11] = XMConvertFloatToHalf(1);
	halves[13] = XMConvertFloatToHalf(0.5f);
	DX12::AffineTransform world;
	world.translate = { 10, 20, -32 };
	world.scale = 2;
	const auto bytes = std::bit_cast<std::array<uint8_t, kGrassRecordBytes>>(halves);
	auto placement = VegetationPlacement(bytes, false, false, world);
	REQUIRE(placement);
	CHECK(*placement == VegetationTransform{ 0, -2, 0, 18, 2, 0, 0, 16, 0, 0, 3, -20 });
	placement = VegetationPlacement(bytes, false, true, world);
	REQUIRE(placement);
	CHECK(*placement == VegetationTransform{ 0, -3, 0, 18, 3, 0, 0, 16, 0, 0, 3, -20 });
	CHECK_FALSE(VegetationPlacement(std::span(bytes).first(kGrassRecordBytes - 1), false, false, world));
	halves[13] = XMConvertFloatToHalf(-1);
	CHECK_FALSE(VegetationPlacement(std::bit_cast<std::array<uint8_t, kGrassRecordBytes>>(halves), false, true, world));
}

TEST_CASE("Vegetation motion follows authored blade weights and rejects invalid tips", "[dx12][scene-prep]")
{
	using namespace DX12Native;
	const std::array<float3, 3> positions{ float3{}, float3{ 1, 2, 20 }, float3{ 0, 0, 10 } };
	std::array<uint8_t, 12> colors{};
	colors[7] = 192;
	DX12::AffineTransform world;
	world.translate = { 90, 14, -13 };
	const auto grass = CaptureVegetationMotion(positions, colors, 4, 0, world, false, 1.25f);
	REQUIRE(grass);
	CHECK(grass->kind == DX12::VegetationMotion::Grass);
	CHECK(grass->tip.z == 20);
	CHECK(grass->weight == Approx(192.f / 255));
	CHECK(grass->root.x == 90);
	CHECK(grass->response.x == 1.25f);
	const auto tree = CaptureVegetationMotion(positions, colors, 4, 0, world, true, 0);
	REQUIRE(tree);
	CHECK(tree->kind == DX12::VegetationMotion::Billboard);
	CHECK(tree->weight == 1);
	CHECK_FALSE(CaptureVegetationMotion({}, {}, 0, 0, world, false, 0));
	CHECK_FALSE(CaptureVegetationMotion(std::span(positions).first(1), colors, 4, 0, world, false, 0));
	CHECK_FALSE(CaptureVegetationMotion(positions, colors, 4, 0, world, false, std::numeric_limits<float>::quiet_NaN()));
	DX12::IlluminationSource source{};
	source.motion = grass;
	CHECK(source.Decode({}, 0)->motion == grass);
}

TEST_CASE("Vegetation refits preserve source BLAS addresses and material IDs across row boundaries", "[dx12][scene-prep]")
{
	using namespace DX12Native;
	std::array<VegetationInstances::Instance, VegetationInstances::kRow> instances{};
	for (auto& instance : instances) {
		instance.InstanceID = 5;
		instance.InstanceMask = 0x40;
		instance.AccelerationStructure = 0x1200;
	}
	VegetationInstances batch;
	batch.Append(std::span(instances).first(1), nullptr);
	DX12::VegetationMotion trunk{};
	trunk.kind = DX12::VegetationMotion::Trunk;
	batch.Append(std::span(instances).last(1), &trunk);
	CHECK(batch.First() + 1 == VegetationInstances::kRow);
	CHECK(batch.hasTrunks);
	CHECK_FALSE(batch.hasBillboards);
	DX12::VegetationMotion grass{};
	batch.Append(std::span(instances).subspan(1), &grass);
	CHECK(batch.Rows() == 1);
	CHECK(batch.First() == 0);
	DX12::VegetationMotion billboard{};
	billboard.kind = DX12::VegetationMotion::Billboard;
	batch.Append(std::span(instances).first(2), &billboard);
	REQUIRE(batch.trees.size() == 3);
	REQUIRE(batch.grass.size() == instances.size() - 1);
	CHECK(batch.fixed.size() == 1);
	CHECK(batch.hasBillboards);
	CHECK(batch.Rows() == 2);
	CHECK(batch.First() + batch.MovingCount() == batch.Rows() * VegetationInstances::kRow);
	CHECK(unsigned(batch.grass[0].desc.InstanceID) == 5u);
	CHECK(unsigned(batch.trees[1].desc.InstanceMask) == 0x40u);
	CHECK(batch.trees[2].desc.AccelerationStructure == instances.front().AccelerationStructure);
}

TEST_CASE("Distant tree records skip hidden or degenerate placements and crop the atlas per model", "[dx12][scene-prep]")
{
	using namespace DX12Native;
	using DirectX::PackedVector::XMConvertFloatToHalf;
	std::array<uint16_t, 8> halves{};
	halves[1] = XMConvertFloatToHalf(128);
	halves[3] = XMConvertFloatToHalf(2);
	halves[5] = XMConvertFloatToHalf(1);
	const auto decode = [&] { return VegetationPlacement(std::bit_cast<std::array<uint8_t, kTreeRecordBytes>>(halves), true, false, {}); };
	CHECK_FALSE(decode());
	halves[6] = XMConvertFloatToHalf(1);
	const auto placement = decode();
	REQUIRE(placement);
	CHECK(*placement == VegetationTransform{ 0, -2, 0, 0, 2, 0, 0, 128, 0, 0, 2, 0 });
	halves[5] = 0;
	CHECK_FALSE(decode());
	DX12::IlluminationCapture capture;
	capture.parts.emplace_back().path = "textures/terrain/trees.dds";
	capture.packedUVs = { DX12::PackHitUV({ 0.125f, 0.5f }), DX12::PackHitUV({ 0.25f, 0.75f }), DX12::PackHitUV({ 0.25f, 0.5f }) };
	REQUIRE(CropTreeBillboard(capture));
	CHECK(capture.parts.front().path == DX12::IlluminationCropKey("textures/terrain/trees.dds", 0.125f, 0.5f, 0.25f, 0.75f));
	CHECK(capture.packedUVs[0] == 0);
	CHECK(capture.packedUVs[1] == DX12::PackHitUV({ 1, 1 }));
	CHECK(capture.packedUVs[2] == DX12::PackHitUV({ 1, 0 }));
	CHECK(capture.uvKey == DX12::IlluminationCapture::UVKey(capture.packedUVs));
	const auto before = capture.Bytes();
	capture.extraPlacements.push_back(*placement);
	CHECK(capture.Bytes() == before + sizeof(VegetationTransform));
	capture.packedUVs.resize(1);
	CHECK_FALSE(CropTreeBillboard(capture));
}

TEST_CASE("Grass atlas detection filters the lower normal map and alpha-weights only keyed surfaces", "[dx12][scene-prep]")
{
	using namespace DirectX;
	constexpr size_t side = DX12::IlluminationTexture::kSide;
	DiffuseSource source;
	ScratchImage image;
	REQUIRE(SUCCEEDED(image.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, side, side * 2, 1, 1)));
	const auto* first = image.GetImage(0, 0, 0);
	REQUIRE(first);
	const uint32_t normal = 0xffff8080, leaf = 0xff00ff00, transparent = 0x000000ff;
	for (size_t y = 0; y < side * 2; ++y)
		for (size_t x = 0; x < side; ++x) {
			const auto texel = y >= side ? normal : x < side / 2 ? leaf : transparent;
			std::memcpy(first->pixels + y * first->rowPitch + x * sizeof(texel), &texel, sizeof(texel));
		}
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DDS_FLAGS_NONE, source.dds)));
	const auto key = DX12::IlluminationGrassKey("grass.dds", 0.03f);
	CHECK(DX12::IlluminationCropKey(key, 0, 0, 1, 1) == key);
	DX12::IlluminationCrop crop;
	std::string_view path = key;
	REQUIRE(crop.Parse(path));
	CHECK(path == "grass.dds");
	CHECK(crop.grassThreshold == 0.03f);
	REQUIRE(source.Read(0, crop));
	CHECK(source.tile.pixels.front() == leaf);
	CHECK(source.tile.pixels.back() == transparent);
	CHECK(source.tile.average.x == 0);
	CHECK(source.tile.average.y == Approx(1.f));
	REQUIRE(source.Read());
	CHECK(source.tile.pixels.back() == normal);
	CHECK(source.tile.average.x > 0);
	path = "grass.dds|g7fc00000";
	CHECK_FALSE(crop.Parse(path));
}

TEST_CASE("Grass mip probe accepts a BC1 diffuse and reads only one extra block", "[dx12][scene-prep]")
{
	using namespace DirectX;
	DiffuseSource source;
	std::array<uint8_t, 8> red{ 0, 0xF8 };
	Image image{ 4, 4, DXGI_FORMAT_BC1_UNORM, red.size(), red.size(), red.data() };
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image, DDS_FLAGS_NONE, source.dds)));
	DX12::IlluminationCrop crop;
	const auto key = DX12::IlluminationGrassKey("grass.dds", 0.03f);
	std::string_view path = key;
	REQUIRE(crop.Parse(path));
	REQUIRE(source.Read(0, crop));
	CHECK(source.bytesRead == NativeTextures::kDDSMinimumHeaderBytes + red.size() * 2);
	CHECK(source.tile.pixels.back() == 0xff0000ff);
	CHECK(source.tile.average.x == Approx(1.f));
}

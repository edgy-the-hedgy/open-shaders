#include "GlowingSurfaces.h"

#include "DX12NativeSceneInputs.h"
#include "DX12TaskScheduler.h"
#include "IlluminationCapture.h"
#include "IlluminationCrop.h"
#include "IlluminationTextures.h"
#include "Utils/TracyZones.h"
#include "WindowSky.h"

#include <span>

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kRetryFrames = 15;
		constexpr size_t kMaxEmitters = 1024;

		/** @brief Colour lookup into a small texture tile, or a constant while there is none. */
		struct TileColor
		{
			std::shared_ptr<const DX12::IlluminationTexture> tile;
			float3 constant{ 1, 1, 1 };

			float3 At(float2 uv, bool mapped, uint32_t flags) const
			{
				if (!tile)
					return constant;
				if (!mapped)
					return tile->average;
				constexpr uint32_t side = DX12::IlluminationTexture::kSide;
				const auto texel = [&](float value, uint32_t clamp) {
					constexpr float edge = 0.5f / side;
					const float coord = flags & clamp ? std::clamp(value, edge, 1.f - edge) : value - std::floor(value);
					return coord * side - 0.5f;
				};
				const float u = texel(uv.x, kPhysicalClampU), v = texel(uv.y, kPhysicalClampV);
				const auto x = int32_t(std::floor(u)), y = int32_t(std::floor(v));
				const auto sample = [&](int32_t i, int32_t j) {
					const auto index = (uint32_t(j) % side) * side + uint32_t(i) % side;
					const DirectX::PackedVector::XMUBYTEN4 packed(tile->pixels[index]);
					float3 color;
					DirectX::XMStoreFloat3(&color, DirectX::XMColorSRGBToRGB(DirectX::PackedVector::XMLoadUByteN4(&packed)));
					return color;
				};
				const auto top = float3::Lerp(sample(x, y), sample(x + 1, y), u - float(x));
				const auto bottom = float3::Lerp(sample(x, y + 1), sample(x + 1, y + 1), u - float(x));
				return float3::Lerp(top, bottom, v - float(y));
			}
		};

		float2 UnpackUV(uint32_t packed)
		{
			using DirectX::PackedVector::XMConvertHalfToFloat;
			return { XMConvertHalfToFloat(uint16_t(packed)), XMConvertHalfToFloat(uint16_t(packed >> 16)) };
		}

		std::vector<float2> SpreadPoints(uint32_t divisions)
		{
			std::vector<float2> points;
			const float cell = 1.0f / divisions;
			for (uint32_t i = 0; i < divisions; ++i) {
				for (uint32_t j = 0; i + j < divisions; ++j) {
					points.push_back({ (i + 1.0f / 3.0f) * cell, (j + 1.0f / 3.0f) * cell });
					if (i + j + 1 < divisions)
						points.push_back({ (i + 2.0f / 3.0f) * cell, (j + 2.0f / 3.0f) * cell });
				}
			}
			return points;
		}

		struct GlowTarget
		{
			float3 emission;
			std::vector<GlowSample>* samples;
			float dimmest;
		};

		void SamplePart(const DX12::Shape& shape, size_t first, size_t triangleEnd, const TileColor& glow, const TileColor& base,
			const DX12::IlluminationPart& part, std::span<const GlowTarget> targets)
		{
			if (triangleEnd <= first)
				return;
			const auto flags = part.physical ? part.physical->params.flags : 0u;
			const bool vertexTint = (flags & kPhysicalMarked) && (flags & kPhysicalVertexColor) && !part.glowPath.empty();
			constexpr size_t kMaxTriangles = 4096, kFewTriangles = 64, kSomeTriangles = 1024;
			const auto count = triangleEnd - first;
			const auto points = SpreadPoints(count <= kFewTriangles ? 4 : count <= kSomeTriangles ? 2 :
																									1);
			const auto stride = std::max<size_t>(1, (count + kMaxTriangles - 1) / kMaxTriangles);
			for (size_t triangle = first; triangle < triangleEnd; triangle += stride) {
				float3 p[3];
				float2 uv[3]{};
				float3 tint[3]{ { 1, 1, 1 }, { 1, 1, 1 }, { 1, 1, 1 } };
				bool valid = true;
				for (size_t j = 0; j < 3 && valid; ++j) {
					const auto vertex = shape.indices[triangle * 3 + j];
					valid = vertex < shape.positions.size();
					if (!valid)
						break;
					p[j] = ToWorld(shape.transform, shape.positions[vertex]);
					const auto corner = shape.alphaBaked ? triangle * 3 + j : vertex;
					if (part.hasUV && corner < shape.illumination->packedUVs.size())
						uv[j] = UnpackUV(shape.illumination->packedUVs[corner]);
					if (vertexTint && corner < shape.illumination->vertexData.size()) {
						const DirectX::PackedVector::XMUBYTEN4 rgba(shape.illumination->vertexData[corner][0]);
						DirectX::XMStoreFloat3(&tint[j], DirectX::PackedVector::XMLoadUByteN4(&rgba));
					}
				}
				if (!valid)
					continue;
				auto normal = (p[1] - p[0]).Cross(p[2] - p[0]);
				const float doubled = normal.Length();
				if (!(doubled > 0) || !std::isfinite(doubled))
					continue;
				normal /= doubled;
				for (const auto& b : points) {
					const float a = 1 - b.x - b.y;
					const auto at = uv[0] * a + uv[1] * b.x + uv[2] * b.y;
					const auto glowColor = glow.At(at, part.hasUV, flags);
					const auto baseColor = base.At(at, part.hasUV, flags);
					float3 linear{};
					if (vertexTint) {
						const auto rgb = tint[0] * a + tint[1] * b.x + tint[2] * b.y;
						DirectX::XMStoreFloat3(&linear, DirectX::XMColorSRGBToRGB(DirectX::XMLoadFloat3(&rgb)));
					}
					for (const auto& target : targets) {
						auto radiance = target.emission * glowColor * baseColor;
						if (vertexTint)
							radiance *= linear;
						if (PeakChannel(radiance) >= target.dimmest)
							target.samples->push_back({ p[0] * a + p[1] * b.x + p[2] * b.y, normal, radiance, doubled * 0.5f * stride / points.size() });
					}
				}
			}
		}
	}

	struct GlowingSurfaces::MovingGlow
	{
		std::shared_ptr<const DX12::Shape> shape;
		std::atomic<std::shared_ptr<const Emitters>> emitters;
	};

	struct GlowingSurfaces::State
	{
		DX12::IlluminationTextures textures;
		std::atomic<std::shared_ptr<const Emitters>> result;
		std::atomic<bool> running{ false }, complete{ false }, failed{ false };
		struct StaticGlow
		{
			std::shared_ptr<const DX12::Shape> shape;
			Emitters lamps;
			bool ready = false;
		};
		std::weak_ptr<const DX12::Grid> retryGrid;
		uint64_t retryRevision = 0;
		std::vector<StaticGlow> retryShapes;

		/** @brief Returns false while the texture is loading. An unreadable glow map leaves the surface dark. */
		bool Load(const std::string& path, const float3& missing, TileColor& color)
		{
			if (path.empty())
				return true;
			auto tile = textures.Request(path);
			if (!tile)
				return false;
			if (tile->valid)
				color.tile = std::move(tile);
			else
				color.constant = missing;
			return true;
		}

		/** @brief Adds the lamps of one shape. Returns false while a texture is loading. */
		bool SearchShape(const DX12::Shape& shape, Emitters& emitters, bool still)
		{
			constexpr float kNeutral = 0.18f;
			const auto& parts = shape.illumination->parts;
			const size_t triangles = shape.indices.size() / 3;
			std::vector<GlowSample> samples, ownGlow, panes, glass;
			bool loaded = true, named = false;
			uint32_t reference = shape.source.formID;
			for (size_t i = 0; i < parts.size(); ++i) {
				const auto& part = parts[i];
				const bool glows = part.Glows();
				const bool window = still && part.window, listed = still && glows && IsListedWindow(part.path);
				if (!window && !glows)
					continue;
				TileColor glow, base;
				const bool plain = (part.flags & DX12::kIlluminationSelfLit) != 0 ||
				                   (part.physical && (part.physical->params.flags & kPhysicalMarked));
				const bool ready = Load(DX12::IlluminationMapKey(part.glowPath, DX12::IlluminationCrop::kGlowSuffix), {}, glow);
				if (!(plain || Load(part.path, { kNeutral, kNeutral, kNeutral }, base)) || !ready) {
					loaded = false;
					continue;
				}
				const size_t triangleEnd = i + 1 < parts.size() ? parts[i + 1].firstTriangle : triangles;
				glass.clear();
				constexpr size_t kGlowTargets = 2;
				std::array<GlowTarget, kGlowTargets> targets{};
				size_t count = 0;
				const auto emission = [&](const float3& color) { return plain ? color : color * part.tint; };
				if (glows)
					targets[count++] = { emission(part.emission), window || listed ? &ownGlow : &samples, kMinGlowRadiance };
				if (window || listed)
					targets[count++] = { emission(window ? part.skyGlow : part.emission), &glass, 0.0f };
				SamplePart(shape, part.firstTriangle, std::min(triangleEnd, triangles), glow, base, part, std::span(targets).first(count));
				if (window || listed) {
					KeepPanes(glass);
					panes.insert(panes.end(), glass.begin(), glass.end());
				}
				if (window && !reference)
					reference = part.skyReference;
				named |= listed;
			}
			AppendGlowEmitters(samples, emitters);
			for (auto* group : { &ownGlow, &panes }) {
				const size_t first = emitters.size();
				AppendGlowEmitters(*group, emitters);
				for (auto& emitter : std::span(emitters).subspan(first)) {
					emitter.window = group == &panes;
					emitter.glows = !emitter.window;
					emitter.listed = named;
					emitter.reference = reference;
				}
			}
			return loaded;
		}

		void SearchMover(MovingGlow& mover)
		{
			auto emitters = std::make_shared<Emitters>();
			if (SearchShape(*mover.shape, *emitters, false))
				mover.emitters.store(std::move(emitters), std::memory_order_release);
		}

		void Search(std::shared_ptr<const SceneInputs> inputs, const std::shared_ptr<const DX12::Grid>& grid)
		{
			ZoneScopedN("DirectLighting::FindGlowingSurfaces");
			// A partial TLAS and the full scene can share residency while exposing different sets of windows.
			const auto revision = inputs ? inputs->geometryRevision : grid->geometryRevision;
			if (retryGrid.lock() != grid || retryRevision != revision) {
				retryGrid = grid;
				retryRevision = revision;
				retryShapes.clear();
				if (!inputs)
					inputs = CollectSceneInputs(grid);
				for (const auto& shape : inputs->geometry) {
					if (shape && shape->illumination && std::ranges::any_of(shape->illumination->parts,
							[](const auto& part) { return part.window || part.Glows(); }))
						retryShapes.push_back({ shape, {}, false });
				}
			}
			auto emitters = std::make_shared<Emitters>();
			bool loaded = true;
			[[maybe_unused]] int64_t searched = 0;
			for (auto& entry : retryShapes) {
				if (!entry.ready) {
					entry.lamps.clear();
					entry.ready = SearchShape(*entry.shape, entry.lamps, true);
					++searched;
				}
				loaded &= entry.ready;
				const size_t count = std::min(kMaxEmitters - emitters->size(), entry.lamps.size());
				emitters->insert(emitters->end(), entry.lamps.begin(), entry.lamps.begin() + count);
				if (emitters->size() == kMaxEmitters)
					break;
			}
			TracyPlot("DX12.Direct.GlowShapesScanned", searched);
			if (loaded) {
				retryShapes.clear();
				retryGrid.reset();
			}
			result.store(std::move(emitters), std::memory_order_release);
			complete.store(loaded, std::memory_order_release);
		}
	};

	GlowingSurfaces::GlowingSurfaces() :
		state(std::make_shared<State>()) {}

	void GlowingSurfaces::Reset()
	{
		if (!observedScope)
			return;
		state = std::make_shared<State>();
		moving.clear();
		found = linked = nullptr;
		published.store(nullptr, std::memory_order_release);
		observed.reset();
		observedScope = 0;
	}

	std::shared_ptr<const GlowingSurfaces::Emitters> GlowingSurfaces::Get() const
	{
		return published.load(std::memory_order_acquire);
	}

	void GlowingSurfaces::RefreshWindows(uint32_t frame)
	{
		auto fixed = state->result.load(std::memory_order_acquire);
		const bool searched = found != fixed;
		if (!fixed || (!searched && frame - lastLink < kRetryFrames))
			return;
		found = std::move(fixed);
		lastLink = frame;
		auto fresh = std::make_shared<Emitters>(*found);
		RefreshWindowLinks(*fresh);
		if (searched || !std::ranges::equal(*fresh, *linked, {}, &GlowEmitter::region, &GlowEmitter::region))
			linked = std::move(fresh);
	}

	void GlowingSurfaces::Publish(const std::vector<GlowingMover>& movers)
	{
		auto fixed = linked;
		std::shared_ptr<Emitters> combined;
		for (const auto& mover : movers) {
			const auto known = moving.find(mover.shape.get());
			const auto emitters = known != moving.end() ? known->second->emitters.load(std::memory_order_acquire) : nullptr;
			if (!emitters || emitters->empty())
				continue;
			if (!combined)
				combined = fixed ? std::make_shared<Emitters>(*fixed) : std::make_shared<Emitters>();
			for (const auto& emitter : *emitters)
				combined->push_back(PlaceGlowEmitter(emitter, mover.transform));
		}
		published.store(combined ? std::move(combined) : std::move(fixed), std::memory_order_release);
	}

	void GlowingSurfaces::Update(const std::shared_ptr<const SceneInputs>& inputs, const std::vector<GlowingMover>& movers, uint32_t scope, uint32_t frame,
		std::shared_ptr<const DX12::Grid> grid)
	{
		if (inputs)
			grid = inputs->residency;
		if (!grid)
			return;
		if (observedScope != scope) {
			Reset();
			observedScope = scope;
		}
		RefreshWindows(frame);
		Publish(movers);
		if (state->running.load(std::memory_order_acquire) || state->failed.load(std::memory_order_relaxed) || frame - lastAttempt < kRetryFrames)
			return;
		const bool search = observed.lock() != grid || !state->complete.load(std::memory_order_acquire);
		std::erase_if(moving, [](const auto& entry) { return entry.second->shape.use_count() == 1; });
		std::vector<std::shared_ptr<MovingGlow>> pending;
		for (const auto& mover : movers) {
			const auto [entry, added] = moving.try_emplace(mover.shape.get());
			if (added) {
				entry->second = std::make_shared<MovingGlow>();
				entry->second->shape = mover.shape;
			}
			if (!entry->second->emitters.load(std::memory_order_acquire))
				pending.push_back(entry->second);
		}
		if (!search && pending.empty())
			return;
		const auto scheduler = DX12::GetTaskScheduler();
		if (!scheduler)
			return;
		lastAttempt = frame;
		state->running.store(true, std::memory_order_release);
		const bool accepted = scheduler->TrySubmit(DX12::TaskLane::StaticGuide, [held = state, inputs, grid, search, pending = std::move(pending)] {
			try {
				if (search)
					held->Search(inputs, grid);
				for (const auto& mover : pending)
					held->SearchMover(*mover);
			} catch (const std::exception& error) {
				held->failed.store(true, std::memory_order_relaxed);
				logger::error("[Direct Lighting] Glowing surfaces are unavailable until the next reset: {}", error.what());
			} catch (...) {
				held->failed.store(true, std::memory_order_relaxed);
				logger::error("[Direct Lighting] Glowing surfaces are unavailable until the next reset.");
			}
			held->running.store(false, std::memory_order_release);
		});
		if (accepted)
			observed = grid;
		else
			state->running.store(false, std::memory_order_release);
	}
}

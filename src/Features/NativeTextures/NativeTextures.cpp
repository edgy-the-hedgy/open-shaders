#include "NativeTextures.h"
#include "TextureSourcePolicy.h"

#include "Features/DX12/DX12TaskScheduler.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSResourceNiBinaryStream.h"
#include "RE/B/BSTextureSet.h"
#include "Utils/StringUtils.h"
#include "Utils/TracyZones.h"

#include <DirectXTex.h>
#include <algorithm>
#include <array>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>

namespace NativeTextures
{
	namespace
	{
		enum class HeaderState : uint8_t { Queued, Ready, Unavailable };

		struct Source
		{
			uint32_t roles = 0;
			bool ordinaryMaterial = true;
			HeaderState header = HeaderState::Queued;
			uint64_t bytes = 0;
			DirectX::TexMetadata metadata{};
		};

		struct HeaderResult
		{
			uint64_t bytes = 0;
			DirectX::TexMetadata metadata{};
			bool valid = false;
		};

		HeaderResult InspectHeader(const std::string& path)
		{
			ZoneScopedN("NativeTextures::InspectHeader");
			HeaderResult result;
			RE::BSResourceNiBinaryStream stream(path);
			if (!stream.good() || !stream.stream)
				return result;
			result.bytes = stream.stream->totalSize;
			constexpr size_t kDdsHeaderBytes = 4 + 124 + 20;
			std::array<uint8_t, kDdsHeaderBytes> buffer{};
			const auto size = static_cast<uint32_t>(std::min<uint64_t>(result.bytes, buffer.size()));
			if (size < 4 + 124 || !stream.read(buffer.data(), size))
				return result;
			result.valid = SUCCEEDED(DirectX::GetMetadataFromDDSMemory(buffer.data(), size, DirectX::DDS_FLAGS_NONE, result.metadata));
			return result;
		}
	}

	struct Catalog::State
	{
		std::mutex mutex;
		std::unordered_map<std::string, Source> sources;
		std::deque<std::string> pending;
		uint32_t scope = 0;
		bool scheduled = false, retired = false;

		void InspectBatch()
		{
			constexpr size_t kHeadersPerTask = 16;
			for (size_t i = 0; i < kHeadersPerTask; ++i) {
				std::string path;
				{
					std::scoped_lock lock(mutex);
					if (retired || pending.empty())
						break;
					path = std::move(pending.front());
					pending.pop_front();
				}
				HeaderResult result;
				try {
					result = InspectHeader(path);
				} catch (...) {
				}
				std::scoped_lock lock(mutex);
				if (retired)
					break;
				if (const auto entry = sources.find(path); entry != sources.end()) {
					entry->second.header = result.valid ? HeaderState::Ready : HeaderState::Unavailable;
					entry->second.metadata = result.metadata;
					entry->second.bytes = result.bytes;
				}
			}
			std::scoped_lock lock(mutex);
			scheduled = false;
		}
	};

	Catalog::Catalog() : state(std::make_shared<State>()) {}
	Catalog::~Catalog()
	{
		const auto old = state.exchange({});
		if (old) {
			std::scoped_lock lock(old->mutex);
			old->retired = true;
		}
	}

	void Catalog::Observe(RE::BSShaderMaterial& material, uint32_t scope)
	{
		if (!scope || material.GetType() != RE::BSShaderMaterial::Type::kLighting)
			return;
		auto& lighting = static_cast<RE::BSLightingShaderMaterialBase&>(material);
		const auto textures = lighting.GetTextureSet();
		if (!textures)
			return;
		auto current = state.load(std::memory_order_acquire);
		if (!current)
			return;
		bool retired;
		{
			std::scoped_lock lock(current->mutex);
			if (current->scope && current->scope != scope)
				current->retired = true;
			else
				current->scope = scope;
			retired = current->retired;
		}
		if (retired) {
			auto next = std::make_shared<State>();
			next->scope = scope;
			if (!state.compare_exchange_strong(current, next, std::memory_order_acq_rel))
				return;
			current = std::move(next);
		}
		const bool ordinary = lighting.GetFeature() == RE::BSShaderMaterial::Feature::kDefault;
		std::unordered_map<std::string, uint32_t> paths;
		for (uint32_t slot = 0; slot < kAuthoredSlots; ++slot) {
			const auto* authored = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot));
			if (!authored || !*authored)
				continue;
			auto path = Util::NormalizeTexturePath(authored);
			if (Util::IsValidTexturePath(path) && !path.starts_with(kDummyPrefix))
				paths[std::move(path)] |= 1u << slot;
		}
		std::scoped_lock lock(current->mutex);
		if (current->retired || current->scope != scope)
			return;
		for (auto& [path, roles] : paths) {
			const auto [found, inserted] = current->sources.try_emplace(path);
			found->second.roles |= roles;
			found->second.ordinaryMaterial &= ordinary;
			if (inserted)
				current->pending.push_back(path);
		}
	}

	void Catalog::Pump()
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current)
			return;
		{
			std::scoped_lock lock(current->mutex);
			if (current->retired || current->scheduled || current->pending.empty())
				return;
			current->scheduled = true;
		}
		const auto scheduler = DX12::GetTaskScheduler();
		if (scheduler && scheduler->TrySubmit(DX12::TaskLane::TextureMetadata, [current] { current->InspectBatch(); }))
			return;
		std::scoped_lock lock(current->mutex);
		current->scheduled = false;
	}

	void Catalog::Reset()
	{
		const auto old = state.exchange(std::make_shared<State>(), std::memory_order_acq_rel);
		if (old) {
			std::scoped_lock lock(old->mutex);
			old->retired = true;
		}
	}

	nlohmann::json Catalog::GetStatus() const
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current)
			return { { "active", false } };
		std::scoped_lock lock(current->mutex);
		size_t ready = 0, unavailable = 0, candidates = 0, verified = 0;
		uint64_t sourceBytes = 0;
		for (const auto& [path, source] : current->sources) {
			const bool candidate = NormalCandidate(path, source.roles, source.ordinaryMaterial);
			candidates += candidate;
			ready += source.header == HeaderState::Ready;
			unavailable += source.header == HeaderState::Unavailable;
			if (source.header == HeaderState::Ready) {
				sourceBytes += source.bytes;
				const auto& meta = source.metadata;
				verified += candidate && NormalMetadataEligible(meta.dimension == DirectX::TEX_DIMENSION_TEXTURE2D,
					meta.IsCubemap(), meta.arraySize, meta.width, meta.height, meta.mipLevels);
			}
		}
		return { { "active", !current->retired }, { "scope", current->scope }, { "uniqueSources", current->sources.size() },
			{ "headersReady", ready }, { "headersUnavailable", unavailable }, { "headersPending", current->sources.size() - ready - unavailable },
			{ "normalCandidates", candidates }, { "headerEligibleNormalCandidates", verified }, { "sourceFileBytes", sourceBytes },
			{ "phase", "source_preflight" } };
	}
}

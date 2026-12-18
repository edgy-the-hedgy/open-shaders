#include "NativeTextures.h"
#include "TextureSourcePolicy.h"
#include "NativeTextureUpload.h"
#include "Features/DX12/DX12GpuRetirement.h"
#include "RE/N/NiSourceTexture.h"

#include "Features/DX12/DX12TaskScheduler.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSResourceNiBinaryStream.h"
#include "RE/B/BSTextureSet.h"
#include "Utils/StringUtils.h"
#include "Utils/TracyZones.h"

#include <DirectXTex.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>

namespace NativeTextures
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		enum class HeaderState : uint8_t { Queued, Ready, Unavailable };

		struct Source
		{
			uint32_t roles = 0;
			bool ordinaryMaterial = true;
			HeaderState header = HeaderState::Queued;
			uint64_t bytes = 0;
			DirectX::TexMetadata metadata{};
			bool substituted = false, diffuseRequested = false, originalObserved = false, residencyQueued = false, residencyFailed = false;
			Clock::time_point touched{}, lastDiffuseRequest{};
			std::shared_ptr<const ResidentTexture> resident;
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
			std::array<uint8_t, kDDSMaximumHeaderBytes> buffer{};
			const auto size = static_cast<uint32_t>(std::min<uint64_t>(result.bytes, buffer.size()));
			if (size < kDDSMinimumHeaderBytes || !stream.read(buffer.data(), size))
				return result;
			result.valid = SUCCEEDED(DirectX::GetMetadataFromDDSMemory(buffer.data(), size, DirectX::DDS_FLAGS_NO_LEGACY_EXPANSION, result.metadata));
			return result;
		}
	}

	struct Catalog::State
	{
		std::mutex mutex;
		std::unordered_map<std::string, Source> sources;
		std::deque<std::string> pending;
		uint32_t scope = 0;
		bool scheduled = false, retired = false, preferHeaders = true;
		std::deque<std::string> pendingResidency;
		std::shared_ptr<TextureUpload> upload;
		winrt::com_ptr<ID3D12Device> uploadDevice;
		Clock::time_point retryAfter{}, lastTrim{};
		static constexpr auto kDiagnosticIdle = std::chrono::seconds(3);
		uint64_t completedUploads = 0, deferredUploads = 0, failedUploads = 0, evictions = 0;

		~State()
		{
			if (upload && !DX12Native::GpuFenceRetired(upload->fence.get(), upload->readyValue)) {
				const auto dependency = DX12Native::FencePoint(upload->fence.get(), upload->readyValue);
				DX12Native::RetireAfterFences(std::move(upload), std::move(uploadDevice), { dependency });
			}
		}

		void QueueResidency(const std::string& path, Source& source, bool prioritize = true)
		{
			if (source.header != HeaderState::Ready || source.resident || source.residencyQueued || source.residencyFailed)
				return;
			const bool diffuse = source.diffuseRequested && Clock::now() - source.lastDiffuseRequest < kDiagnosticIdle &&
				!source.metadata.IsCubemap() && MaterialSourceEligible(source.metadata, source.bytes);
			if (!diffuse && (!source.substituted || !MaterialSourceEligible(source.metadata, source.bytes)))
				return;
			if (diffuse && prioritize)
				pendingResidency.push_front(path);
			else
				pendingResidency.push_back(path);
			source.residencyQueued = true;
		}

		void RetireUpload()
		{
			if (!upload)
				return;
			if (upload->readyValue == UINT64_MAX && !DX12Native::GpuDeviceRemoved(uploadDevice.get())) {
				// A failed completion signal must not permanently block the bounded upload lane.
				if (SUCCEEDED(upload->queue->Signal(upload->fence.get(), 1)))
					upload->readyValue = 1;
			}
			if (!DX12Native::GpuFenceRetired(upload->fence.get(), upload->readyValue))
				return;
			if (auto found = sources.find(upload->texture->path); found != sources.end()) {
				auto& source = found->second;
				source.residencyQueued = false;
				if (DX12Native::FenceValueCompleted(true, upload->fence->GetCompletedValue(), upload->readyValue)) {
					source.resident = upload->texture;
					++completedUploads;
				} else {
					source.residencyFailed = true;
					++failedUploads;
				}
			}
			upload.reset();
		}

		void UploadOne(winrt::com_ptr<ID3D12Device> device, winrt::com_ptr<ID3D12CommandQueue> queue)
		{
			std::string path;
			DirectX::TexMetadata metadata{};
			{
				std::scoped_lock lock(mutex);
				if (retired || pendingResidency.empty() || upload) {
					scheduled = false;
					return;
				}
				path = std::move(pendingResidency.front());
				pendingResidency.pop_front();
				auto& source = sources.at(path);
				if (!source.substituted && (!source.diffuseRequested || Clock::now() - source.lastDiffuseRequest >= kDiagnosticIdle)) {
					source.residencyQueued = false;
					scheduled = false;
					return;
				}
				metadata = source.metadata;
			}
			std::shared_ptr<TextureUpload> result;
			bool deferred = false;
			try {
				result = UploadOriginalTexture(device.get(), queue.get(), path, metadata, deferred);
			} catch (...) {
			}
			std::scoped_lock lock(mutex);
			if (result) {
				uploadDevice = std::move(device);
				upload = std::move(result); // Retain even if this scene was cancelled during submission.
			} else if (auto found = sources.find(path); found != sources.end()) {
				auto& source = found->second;
				source.residencyQueued = false;
				if (deferred && !retired) {
					++deferredUploads;
					const auto now = Clock::now();
					constexpr auto kIdleLifetime = std::chrono::seconds(2);
					for (auto& [_, entry] : sources) {
						if (entry.resident && entry.resident.use_count() == 1 && now - entry.touched > kIdleLifetime) {
							entry.resident.reset();
							++evictions;
						}
					}
					retryAfter = now + kIdleLifetime;
					QueueResidency(path, source, false);
				} else {
					source.residencyFailed = true;
					++failedUploads;
				}
			}
			scheduled = false;
		}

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
				if (const auto entry = sources.find(path); entry != sources.end() && entry->second.header != HeaderState::Ready) {
					entry->second.header = result.valid ? HeaderState::Ready : HeaderState::Unavailable;
					entry->second.metadata = result.metadata;
					entry->second.bytes = result.bytes;
					QueueResidency(path, entry->second);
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
			{
				std::scoped_lock history(substitutionMutex);
				for (const auto& [path, roles] : directPaths) {
					auto& source = next->sources[path];
					source.roles = roles;
					source.substituted = true;
					source.touched = Clock::now();
					next->pending.push_back(path);
				}
			}
			if (!state.compare_exchange_strong(current, next, std::memory_order_acq_rel))
				return;
			current = std::move(next);
		}
		const bool ordinary = lighting.GetFeature() == RE::BSShaderMaterial::Feature::kDefault;
		const auto diffusePath = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(kDiffuseSlot));
		const auto boundDiffuse = lighting.diffuseTexture && lighting.diffuseTexture->name.c_str() ?
			Util::NormalizeTexturePath(lighting.diffuseTexture->name.c_str()) : std::string{};
		const auto authoredDiffuse = diffusePath ? Util::NormalizeTexturePath(diffusePath) : std::string{};
		const auto normalPath = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(kNormalSlot));
		const auto boundNormal = lighting.normalTexture && lighting.normalTexture->name.c_str() ?
			Util::NormalizeTexturePath(lighting.normalTexture->name.c_str()) : std::string{};
		const auto authoredNormal = normalPath ? Util::NormalizeTexturePath(normalPath) : std::string{};
		const bool dummyBound = boundNormal == kNormalDummyAsset;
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
			auto& source = found->second;
			source.ordinaryMaterial &= ordinary;
			source.touched = Clock::now();
			// Engine materials survive cell changes. Recover original identities from the
			// session registry rather than relying on a replaced NiSourceTexture name.
			{
				std::scoped_lock history(substitutionMutex);
				if (const auto recorded = substitutedPaths.find(path); recorded != substitutedPaths.end())
					source.substituted |= (recorded->second & roles) != 0;
			}
			if (path == authoredNormal && dummyBound && MaterialCandidate(path, roles, true))
				source.substituted = true;
			if (path == authoredDiffuse && boundDiffuse == kWhiteDummyAsset && MaterialCandidate(path, roles, true))
				source.substituted = true;
			if (path == authoredNormal && !boundNormal.empty())
				source.originalObserved |= boundNormal == path;
			if (path == authoredDiffuse && !boundDiffuse.empty())
				source.originalObserved |= boundDiffuse == path;
			if (inserted)
				current->pending.push_back(path);
			current->QueueResidency(path, source);
		}
	}

	bool Catalog::RecordSubstitution(const std::string& path, uint32_t roles, bool direct, const std::function<bool(bool)>& bindDummy)
	{
		if (!bindDummy || !Util::IsValidTexturePath(path) || !MaterialCandidate(path, roles, true))
			return false;
		const auto current = state.load(std::memory_order_acquire);
		if (!current)
			return false;
		HeaderResult result;
		{
			std::scoped_lock lock(current->mutex);
			if (current->retired)
				return false;
			if (auto found = current->sources.find(path); found != current->sources.end()) {
				if (found->second.header == HeaderState::Ready)
					result = { found->second.bytes, found->second.metadata, true };
			}
		}
		if (!result.valid)
			result = InspectHeader(path);
		const auto& meta = result.metadata;
		if (!result.valid || !MaterialSourceEligible(meta, result.bytes) || !bindDummy(meta.IsCubemap()))
			return false;
		std::scoped_lock lock(current->mutex);
		if (current->retired)
			return false;
		auto& source = current->sources[path];
		source.roles |= roles;
		source.header = HeaderState::Ready;
		source.metadata = meta;
		source.bytes = result.bytes;
		source.substituted = true;
		source.touched = Clock::now();
		{
			std::scoped_lock history(substitutionMutex);
			substitutedPaths[path] |= roles;
			if (direct)
				directPaths[path] |= roles;
		}
		current->QueueResidency(path, source);
		substitutionRequests.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	std::shared_ptr<const ResidentTexture> Catalog::Acquire(std::string_view path) const
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current)
			return {};
		std::scoped_lock lock(current->mutex);
		if (current->retired)
			return {};
		auto found = current->sources.find(std::string(path));
		if (found == current->sources.end()) {
			// Direct resources and cached engine materials can outlive a scene epoch.
			// Rehydrate by original path on native demand, never by dummy filename.
			uint32_t roles = 0;
			{
				std::scoped_lock history(substitutionMutex);
				if (const auto recorded = substitutedPaths.find(std::string(path)); recorded != substitutedPaths.end())
					roles = recorded->second;
			}
			if (!roles)
				return {};
			found = current->sources.try_emplace(std::string(path)).first;
			found->second.roles = roles;
			found->second.substituted = true;
			current->pending.push_back(found->first);
		}
		found->second.touched = Clock::now();
		current->QueueResidency(found->first, found->second);
		return found->second.resident;
	}

	DiffuseResolver Catalog::CaptureDiffuseResolver() const
	{
		const auto current = state.load(std::memory_order_acquire);
		return [current](std::span<const std::string> paths, uint32_t scope) {
			DiffuseSnapshot result(paths.size());
			if (!current || !scope)
				return result;
			std::scoped_lock lock(current->mutex);
			if (current->retired || (current->scope && current->scope != scope))
				return result;
			current->scope = scope;
			const auto now = Clock::now();
			for (size_t i = 0; i < paths.size(); ++i) {
				const auto& path = paths[i];
				const bool shaderAsset = (path.starts_with(kNativeSnowAssetPrefix) || path == "shaders\\skin\\skin_detail_n.dds" || path == "shaders\\hair\\tangentshift.dds") && Util::IsValidGameAssetPath(path, "shaders", ".dds");
				if ((!Util::IsValidTexturePath(path) && !shaderAsset) || path.starts_with(kDummyPrefix))
					continue;
				const auto [found, inserted] = current->sources.try_emplace(path);
				auto& source = found->second;
				source.roles |= 1u;
				source.diffuseRequested = true;
				source.lastDiffuseRequest = now;
				source.touched = now;
				if (inserted)
					current->pending.push_back(path);
				current->QueueResidency(path, source);
				if (source.resident && !source.metadata.IsCubemap() && MaterialSourceEligible(source.metadata, source.bytes))
					result[i] = source.resident;
			}
			return result;
		};
	}

	void Catalog::Pump(ID3D12Device* device, ID3D12CommandQueue* queue)
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current)
			return;
		bool residency = false;
		{
			std::scoped_lock lock(current->mutex);
			current->RetireUpload();
			const auto now = Clock::now();
			if (now - current->lastTrim >= State::kDiagnosticIdle) {
				current->lastTrim = now;
				for (auto& [_, source] : current->sources) {
					if (!source.substituted && source.resident && source.resident.use_count() == 1 &&
						now - source.lastDiffuseRequest >= State::kDiagnosticIdle) {
						source.resident.reset();
						++current->evictions;
					}
				}
			}
			if (current->retired || current->scheduled)
				return;
			const bool uploadsAvailable = device && queue && !current->upload && !current->pendingResidency.empty() && now >= current->retryAfter;
			const bool headersAvailable = !current->pending.empty();
			// Header discovery must continue even when a large substituted-normal backlog exists.
			residency = uploadsAvailable && (!headersAvailable || !current->preferHeaders);
			if (uploadsAvailable && headersAvailable)
				current->preferHeaders = residency;
			if (!residency && !headersAvailable)
				return;
			current->scheduled = true;
		}
		const auto scheduler = DX12::GetTaskScheduler();
		if (scheduler) {
			if (residency) {
				winrt::com_ptr<ID3D12Device> retainedDevice;
				winrt::com_ptr<ID3D12CommandQueue> retainedQueue;
				retainedDevice.copy_from(device);
				retainedQueue.copy_from(queue);
				if (scheduler->TrySubmit(DX12::TaskLane::TextureMetadata, [current, retainedDevice, retainedQueue] {
					current->UploadOne(retainedDevice, retainedQueue);
				}))
					return;
			} else if (scheduler->TrySubmit(DX12::TaskLane::TextureMetadata, [current] { current->InspectBatch(); })) {
				return;
			}
		}
		std::scoped_lock lock(current->mutex);
		current->scheduled = false;
	}

	void Catalog::Reset()
	{
		// Retain the session's source identities, but let direct resources be
		// re-requested after an explicit load/reset rather than pinning old scenes.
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
		uint64_t sourceBytes = 0, residentBytes = 0, diffuseCompatibilityBytes = 0, possibleDuplicateBytes = 0;
		size_t substituted = 0, resident = 0, possibleDuplicate = 0, diffuseRequested = 0, diffuseResident = 0;
		size_t diffuseHeaderPending = 0, diffuseHeaderUnavailable = 0, diffuseIneligible = 0, diffuseUploadFailed = 0, diffuseAwaitingResidency = 0;
		for (const auto& [path, source] : current->sources) {
			const bool candidate = NormalCandidate(path, source.roles, source.ordinaryMaterial);
			candidates += candidate;
			substituted += source.substituted;
			diffuseRequested += source.diffuseRequested;
			diffuseResident += source.diffuseRequested && bool(source.resident);
			if (source.diffuseRequested && !source.resident) {
				if (source.header == HeaderState::Queued)
					++diffuseHeaderPending;
				else if (source.header == HeaderState::Unavailable)
					++diffuseHeaderUnavailable;
				else if (source.metadata.IsCubemap() || !MaterialSourceEligible(source.metadata, source.bytes))
					++diffuseIneligible;
				else if (source.residencyFailed)
					++diffuseUploadFailed;
				else
					++diffuseAwaitingResidency;
			}
			const bool duplicate = source.substituted && (source.originalObserved);
			possibleDuplicate += duplicate;
			if (source.resident) {
				++resident;
				residentBytes += source.resident->allocationBytes;
				if (source.diffuseRequested)
					diffuseCompatibilityBytes += source.resident->allocationBytes;
				if (duplicate)
					possibleDuplicateBytes += source.resident->allocationBytes;
			}
			ready += source.header == HeaderState::Ready;
			unavailable += source.header == HeaderState::Unavailable;
			if (source.header == HeaderState::Ready) {
				sourceBytes += source.bytes;
				const auto& meta = source.metadata;
				verified += candidate && NormalSourceEligible(meta, source.bytes);
			}
		}
		return { { "active", !current->retired }, { "scope", current->scope }, { "uniqueSources", current->sources.size() },
			{ "headersReady", ready }, { "headersUnavailable", unavailable }, { "headersPending", current->sources.size() - ready - unavailable },
			{ "normalCandidates", candidates }, { "headerEligibleNormalCandidates", verified }, { "sourceFileBytes", sourceBytes },
			{ "substitutionRequests", substitutionRequests.load(std::memory_order_relaxed) },
			{ "pooledDummyResources", DummyCount() }, { "dummyLogicalTexelBytes", DummyLogicalBytes() },
			{ "substitutedSources", substituted }, { "possibleDuplicateSources", possibleDuplicate },
			{ "diagnosticDiffuseRequests", diffuseRequested }, { "diagnosticDiffuseResident", diffuseResident },
			{ "diagnosticDiffuseHeaderPending", diffuseHeaderPending }, { "diagnosticDiffuseHeaderUnavailable", diffuseHeaderUnavailable },
			{ "diagnosticDiffuseIneligible", diffuseIneligible }, { "diagnosticDiffuseUploadFailed", diffuseUploadFailed },
			{ "diagnosticDiffuseAwaitingResidency", diffuseAwaitingResidency },
			{ "diagnosticDiffuseCompatibilityAllocationBytes", diffuseCompatibilityBytes }, { "possibleDuplicateNativeAllocationBytes", possibleDuplicateBytes },
			{ "residentTextures", resident }, { "residentAllocationBytes", residentBytes },
			{ "pendingResidency", current->pendingResidency.size() },
			{ "pendingTextureBytes", current->upload ? current->upload->texture->allocationBytes : 0 },
			{ "pendingStagingBytes", current->upload ? current->upload->stagingBytes : 0 },
			{ "completedUploads", current->completedUploads }, { "deferredUploads", current->deferredUploads },
			{ "failedUploads", current->failedUploads }, { "evictions", current->evictions },
			{ "phase", "normal_substitution_residency" } };
	}
}

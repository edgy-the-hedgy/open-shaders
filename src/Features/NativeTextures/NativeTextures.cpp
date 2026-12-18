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
			bool ordinaryMaterial = true, eligible = false, headerQueued = false;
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


	// Only successful immutable DDS metadata survives a scene reset. A bounded
	// FIFO avoids rescanning the same archives when a cell is visited again.
	struct Catalog::HeaderCache
	{
		std::mutex mutex;
		std::unordered_map<std::string, HeaderResult> entries;
		std::deque<std::string> order;
		std::atomic<uint64_t> hits{ 0 };

		HeaderResult Read(const std::string& path)
		{
			{
				std::scoped_lock lock(mutex);
				if (const auto found = entries.find(path); found != entries.end()) {
					hits.fetch_add(1, std::memory_order_relaxed);
					return found->second;
				}
			}
			const auto result = InspectHeader(path);
			if (result.valid) {
				std::scoped_lock lock(mutex);
				if (!entries.contains(path)) {
					if (order.size() >= 8192) {
						entries.erase(order.front());
						order.pop_front();
					}
					order.push_back(path);
					entries.emplace(path, result);
				}
			}
			return result;
		}
	};

	struct Catalog::State
	{
		using Budget = DX12Native::VideoMemoryBudget;
		static constexpr uint64_t kWindowBytes = 16 * Budget::kMiB;
		static constexpr size_t kWindowCount = 12;
		static constexpr size_t kQueueLimit = 8192;
		static constexpr auto kDiagnosticIdle = std::chrono::seconds(3);

		struct Preparation
		{
			std::vector<TextureSource> items;
			std::atomic<size_t> next{ 0 };
			std::atomic<unsigned> workers{ 0 };
			std::atomic<bool> cancelled{ false };
			bool launched = false;
			uint64_t reserved = 0;
			// Include abandoned but still scheduled decoders from previous epochs.
			static inline std::atomic<uint64_t> totalReserved{ 0 };

			bool Reserve(uint64_t bytes)
			{
				constexpr uint64_t cap = 128 * Budget::kMiB;
				auto used = totalReserved.load(std::memory_order_relaxed);
				do {
					if (bytes > cap || used > cap - bytes)
						return false;
				} while (!totalReserved.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
				reserved += bytes;
				return true;
			}
			~Preparation()
			{
				items.clear();
				totalReserved.fetch_sub(reserved, std::memory_order_relaxed);
			}

			void Decode()
			{
				for (;;) {
					const auto i = next.fetch_add(1, std::memory_order_relaxed);
					if (i >= items.size() || cancelled.load(std::memory_order_acquire)) break;
					auto& item = items[i];
					try {
						item.decoded = DecodeOriginalTexture(item);
					} catch (...) {
						item.decoded = false;
					}
				}
				workers.fetch_sub(1, std::memory_order_acq_rel);
			}
		};

		std::mutex mutex;
		std::unordered_map<std::string, Source> sources;
		std::deque<std::string> pending, pendingResidency, residents;
		uint32_t scope = 0;
		bool scheduled = false, retired = false;
		std::shared_ptr<HeaderCache> headers;
		winrt::com_ptr<ID3D12Device> uploadDevice;
		Clock::time_point retryAfter{}, lastTrim{}, rateStart = Clock::now();
		uint64_t completedUploads = 0, deferredUploads = 0, failedUploads = 0, evictions = 0;
		uint64_t batchSubmissions = 0, peakPreparationBytes = 0, deduplicatedRequests = 0, residentBytes = 0;
		uint64_t rateBytes = 0, uploadBytesPerSecond = 0;
		uint64_t pendingTextureBytes = 0, pendingStagingBytes = 0, pooledStagingBytes = 0;
		size_t pendingBatches = 0, pendingTextures = 0, activePreparations = 0, rejectedJobs = 0;

		// Owned only by the serialized TextureMetadata lane. The engine thread
		// never maps, allocates, polls a fence or traverses the source table.
		std::array<std::shared_ptr<TextureUpload>, 2> slots{};
		std::shared_ptr<Preparation> preparation;
		Budget budget;
		size_t window = kWindowCount;

		explicit State(std::shared_ptr<HeaderCache> cache) : headers(std::move(cache)) {}
		~State()
		{
			if (preparation)
				preparation->cancelled.store(true, std::memory_order_release);
			for (auto& slot : slots) {
				if (slot && slot->readyValue && !DX12Native::GpuFenceRetired(slot->fence.get(), slot->readyValue)) {
					const auto dependency = DX12Native::FencePoint(slot->fence.get(), slot->readyValue);
					DX12Native::RetireAfterFences(std::move(slot), uploadDevice, { dependency });
				}
			}
		}

		void QueueHeader(const std::string& path, Source& source)
		{
			if (source.header != HeaderState::Queued || source.headerQueued || pending.size() >= kQueueLimit)
				return;
			pending.push_back(path);
			source.headerQueued = true;
		}

		void QueueResidency(const std::string& path, Source& source, bool prioritize = true)
		{
			if (source.header == HeaderState::Queued) {
				QueueHeader(path, source);
				return;
			}
			if (source.resident || source.residencyQueued) {
				++deduplicatedRequests;
				return;
			}
			if (!source.eligible || source.residencyFailed || pendingResidency.size() >= kQueueLimit)
				return;
			const bool diffuse = source.diffuseRequested && Clock::now() - source.lastDiffuseRequest < kDiagnosticIdle &&
				!source.metadata.IsCubemap();
			if (!diffuse && !source.substituted)
				return;
			if (diffuse && prioritize)
				pendingResidency.push_front(path);
			else
				pendingResidency.push_back(path);
			source.residencyQueued = true;
		}

		void Trim(bool pressure)
		{
			// Release COM objects outside the lock shared with engine observation.
			std::array<std::shared_ptr<const ResidentTexture>, 256> released{};
			size_t count = 0;
			std::scoped_lock lock(mutex);
			const auto now = Clock::now();
			if (!pressure && now - lastTrim < std::chrono::milliseconds(100))
				return;
			lastTrim = now;
			// Rotate over a bounded slice. The current frame owns a strong
			// reference to every SRV it uses, independently of the catalog.
			for (size_t n = std::min<size_t>(residents.size(), pressure ? 256 : 64); n; --n) {
				auto& source = sources.at(residents.front());
				if (source.resident.use_count() == 1 && now - source.touched >
					(pressure ? std::chrono::seconds(2) : (source.substituted ? std::chrono::seconds(30) : kDiagnosticIdle))) {
					residentBytes -= source.resident->allocationBytes;
					released[count++] = std::move(source.resident);
					++evictions;
				} else {
					auto path = std::move(residents.front());
					residents.push_back(std::move(path));
				}
				residents.pop_front();
			}
		}

		void RetireUploads()
		{
			for (auto& slot : slots) {
				if (!slot || !slot->readyValue)
					continue;
				if (slot->readyValue == UINT64_MAX && !DX12Native::GpuDeviceRemoved(uploadDevice.get())) {
					if (SUCCEEDED(slot->queue->Signal(slot->fence.get(), slot->sequence)))
						slot->readyValue = slot->sequence;
				}
				if (!DX12Native::GpuFenceRetired(slot->fence.get(), slot->readyValue))
					continue;
				const bool success = DX12Native::FenceValueCompleted(true, slot->fence->GetCompletedValue(), slot->readyValue);
				{
					std::scoped_lock lock(mutex);
					for (const auto& texture : slot->textures) {
						auto& source = sources.at(texture->path);
						source.residencyQueued = false;
						if (success) {
							residents.push_back(texture->path);
							source.resident = texture;
							source.touched = Clock::now();
							residentBytes += texture->allocationBytes;
							++completedUploads;
						} else {
							source.residencyFailed = true;
							++failedUploads;
						}
					}
					if (success) rateBytes += slot->sourceBytes;
				}
				slot->textures.clear();
				slot->readyValue = 0;
				if (slot->stagingBytes > kWindowBytes)
					slot->ReleaseStaging();
			}
		}

		void InspectBatch()
		{
			constexpr size_t kHeadersPerTask = 24;
			for (size_t i = 0; i < kHeadersPerTask; ++i) {
				std::string path;
				{
					std::scoped_lock lock(mutex);
					if (retired || pending.empty())
						break;
					path = std::move(pending.front());
					pending.pop_front();
					if (sources.at(path).header != HeaderState::Queued)
						continue;
				}
				HeaderResult result;
				try {
					result = headers->Read(path);
				} catch (...) {}
				const bool eligible = result.valid && MaterialSourceEligible(result.metadata, result.bytes);
				std::scoped_lock lock(mutex);
				if (retired) break;
				auto& source = sources.at(path);
				source.headerQueued = false;
				if (source.header == HeaderState::Queued) {
					source.header = result.valid ? HeaderState::Ready : HeaderState::Unavailable;
					source.metadata = result.metadata;
					source.bytes = result.bytes;
					source.eligible = eligible;
					QueueResidency(path, source);
				}
			}
		}

		void ReadBatch()
		{
			ZoneScopedN("NativeTextures::ReadBatch");
			{
				std::scoped_lock lock(mutex);
				if (retired || pendingResidency.empty() || Clock::now() < retryAfter)
					return;
			}
			// No CPU window or DDS reads while the adapter has no usable headroom.
			if (!budget.Query(uploadDevice.get(), 0).effectiveBytes) {
				Trim(true);
				std::scoped_lock lock(mutex);
				++deferredUploads;
				retryAfter = Clock::now() + std::chrono::milliseconds(150);
				return;
			}
			auto next = std::make_shared<Preparation>();
			next->items.reserve(window);
			{
				std::scoped_lock lock(mutex);
				if (retired || Clock::now() < retryAfter) return;
				for (size_t n = 0; n < kWindowCount && next->items.size() < window && !pendingResidency.empty(); ++n) {
					auto& path = pendingResidency.front();
					auto& source = sources.at(path);
					if (!source.substituted && (!source.diffuseRequested || Clock::now() - source.lastDiffuseRequest >= kDiagnosticIdle)) {
						source.residencyQueued = false;
						pendingResidency.pop_front();
						continue;
					}
					// Large originals run alone. The aggregate reservation also
					// bounds transient decoded pixels (no legacy DDS expansion).
					if ((!next->items.empty() && next->reserved + source.bytes > kWindowBytes) ||
						!next->Reserve(source.bytes))
						break;
					auto& item = next->items.emplace_back();
					item.path = std::move(path);
					item.bytes = source.bytes;
					item.metadata = source.metadata;
					pendingResidency.pop_front();
				}
				if (next->items.empty()) return;
				peakPreparationBytes = std::max(peakPreparationBytes, next->reserved);
				activePreparations = next->items.size();
			}
			preparation = std::move(next);
			for (auto& item : preparation->items) {
				try {
					if (ReadOriginalTexture(item)) continue;
				} catch (...) {}
				item.encoded.clear();
			}
		}

		void LaunchDecoders()
		{
			const auto scheduler = DX12::PeekTaskScheduler();
			if (!scheduler) return;
			const auto workers = std::min<size_t>(preparation->items.size(), 4);
			for (size_t i = 0; i < workers; ++i) {
				preparation->workers.fetch_add(1, std::memory_order_relaxed);
				bool submitted = false;
				try {
					submitted = scheduler->TrySubmit(DX12::TaskLane::SceneDecode, [job = preparation] { job->Decode(); });
				} catch (...) {}
				if (!submitted) {
					preparation->workers.fetch_sub(1, std::memory_order_acq_rel);
					std::scoped_lock lock(mutex);
					++rejectedJobs;
					break;
				}
				preparation->launched = true;
			}
		}

		void Submit(size_t index, ID3D12CommandQueue* queue)
		{
			auto& slot = slots[index];
			auto& other = slots[index ^ 1u];
			UploadResult status = UploadResult::Budget;
			try {
				if (!slot) slot = std::make_shared<TextureUpload>();
				status = UploadOriginalTextures(uploadDevice.get(), queue, preparation->items, *slot, budget,
					other ? other->stagingBytes : 0);
			} catch (...) {
				// An unsubmitted list can be discarded, including a partially staged copy.
				if (slot && slot->readyValue)
					status = UploadResult::Submitted;
				else
					slot.reset();
			}
			if (status == UploadResult::Busy) {
				if (other && !other->readyValue)
					other->ReleaseStaging();
				return;
			}
			if (status == UploadResult::Budget) {
				Trim(true);
				for (auto& candidate : slots)
					if (candidate && !candidate->readyValue)
						candidate->ReleaseStaging();
			}
			auto completed = std::move(preparation);
			std::scoped_lock lock(mutex);
			if (status == UploadResult::Submitted) {
				++batchSubmissions;
				window = std::min(window + 1u, kWindowCount);
				TracyPlot("NativeTextures.UploadBatch", int64_t(slot->textures.size()));
			} else if (status == UploadResult::Budget) {
				window = std::max<size_t>(1, window / 2);
				retryAfter = Clock::now() + std::chrono::milliseconds(150);
			}
			for (const auto& item : completed->items) {
				if (status == UploadResult::Submitted && item.submitted)
					continue;
				auto& source = sources.at(item.path);
				source.residencyQueued = false;
				if (status == UploadResult::Budget && item.decoded && !retired) {
					++deferredUploads;
					QueueResidency(item.path, source, false);
				} else {
					source.residencyFailed = true;
					++failedUploads;
				}
			}
		}

		void Advance(ID3D12CommandQueue* queue)
		{
			ZoneScopedN("NativeTextures::Advance");
			RetireUploads();
			{
				std::scoped_lock lock(mutex);
				if (retired) return;
			}
			Trim(false);
			InspectBatch();
			if (!queue || !uploadDevice || DX12Native::GpuDeviceRemoved(uploadDevice.get())) return;
			for (size_t i = 0; i < slots.size(); ++i) {
				if (slots[i] && slots[i]->readyValue) continue;
				{
					std::scoped_lock lock(mutex);
					if (retired) return;
				}
				if (preparation && preparation->launched) {
					if (preparation->workers.load(std::memory_order_acquire)) break;
					Submit(i, queue);
					if (preparation) break;  // Other slot still owns the staging allowance.
					if (slots[i] && slots[i]->readyValue) continue;
				}
				if (!preparation) ReadBatch();
				if (preparation) LaunchDecoders();
				break;
			}
		}

		void Service(ID3D12CommandQueue* queue)
		{
			try {
				Advance(queue);
			} catch (const std::exception& e) {
				logger::warn("[NativeTextures] Streaming step deferred: {}", e.what());
			} catch (...) {}
			std::scoped_lock lock(mutex);
			pendingBatches = pendingTextures = 0;
			pendingTextureBytes = pendingStagingBytes = pooledStagingBytes = 0;
			for (const auto& slot : slots) {
				if (!slot) continue;
				if (!slot->readyValue) {
					pooledStagingBytes += slot->stagingBytes;
					continue;
				}
				++pendingBatches;
				pendingTextures += slot->textures.size();
				pendingTextureBytes += slot->textureBytes;
				pendingStagingBytes += slot->stagingBytes;
			}
			activePreparations = preparation ? preparation->items.size() : 0;
			const auto now = Clock::now();
			if (now - rateStart >= std::chrono::seconds(1)) {
				uploadBytesPerSecond = uint64_t(double(rateBytes) / std::chrono::duration<double>(now - rateStart).count());
				TracyPlot("NativeTextures.UploadBytesPerSecond", int64_t(uploadBytesPerSecond));
				TracyPlot("NativeTextures.ResidentBytes", int64_t(residentBytes));
				rateBytes = 0;
				rateStart = now;
			}
			scheduled = false;
		}

		nlohmann::json StreamingStatus() const
		{
			return { { "active", !retired }, { "scope", scope }, { "uniqueSources", sources.size() },
				{ "headersPending", pending.size() }, { "pendingResidency", pendingResidency.size() },
				{ "residentTextures", residents.size() }, { "residentAllocationBytes", residentBytes },
				{ "pendingTextureBytes", pendingTextureBytes }, { "pendingStagingBytes", pendingStagingBytes },
				{ "pendingUploads", pendingTextures + activePreparations + pendingResidency.size() },
				{ "pendingBatches", pendingBatches }, { "pooledStagingBytes", pooledStagingBytes },
				{ "completedUploads", completedUploads }, { "deferredUploads", deferredUploads },
				{ "failedUploads", failedUploads }, { "evictions", evictions },
				{ "batchSubmissions", batchSubmissions }, { "activePreparations", activePreparations },
				{ "uploadBytesPerSecond", Clock::now() - rateStart > std::chrono::seconds(2) ? uint64_t(0) : uploadBytesPerSecond }, { "peakPreparationBytes", peakPreparationBytes },
				{ "deduplicatedRequests", deduplicatedRequests }, { "rejectedJobs", rejectedJobs },
				{ "headerCacheHits", headers->hits.load(std::memory_order_relaxed) } };
		}
	};

	Catalog::Catalog() : headers(std::make_shared<HeaderCache>()), state(std::make_shared<State>(headers)) {}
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
			auto next = std::make_shared<State>(headers);
			next->scope = scope;
			// Substitutions are rehydrated by Acquire or the immutable frame's
			// resolver. Do not eagerly enqueue every direct texture ever seen.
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
		std::array<std::pair<std::string, uint32_t>, kAuthoredSlots> paths{};
		size_t count = 0;
		for (uint32_t slot = 0; slot < kAuthoredSlots; ++slot) {
			const auto* authored = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot));
			if (!authored || !*authored)
				continue;
			auto path = Util::NormalizeTexturePath(authored);
			if (!Util::IsValidTexturePath(path) || path.starts_with(kDummyPrefix))
				continue;
			size_t index = 0;
			while (index < count && paths[index].first != path) ++index;
			if (index == count) paths[count++].first = std::move(path);
			paths[index].second |= 1u << slot;
		}
		std::scoped_lock lock(current->mutex);
		if (current->retired || current->scope != scope)
			return;
		std::scoped_lock history(substitutionMutex);
		for (size_t i = 0; i < count; ++i) {
			auto& [path, roles] = paths[i];
			const auto found = current->sources.try_emplace(path).first;
			found->second.roles |= roles;
			auto& source = found->second;
			source.ordinaryMaterial &= ordinary;
			source.touched = Clock::now();
			// Engine materials survive cell changes. Recover original identities from the
			// session registry rather than relying on a replaced NiSourceTexture name.
			if (const auto recorded = substitutedPaths.find(path); recorded != substitutedPaths.end())
				source.substituted |= (recorded->second & roles) != 0;
			if (path == authoredNormal && dummyBound && MaterialCandidate(path, roles, true))
				source.substituted = true;
			if (path == authoredDiffuse && boundDiffuse == kWhiteDummyAsset && MaterialCandidate(path, roles, true))
				source.substituted = true;
			if (path == authoredNormal && !boundNormal.empty())
				source.originalObserved |= boundNormal == path;
			if (path == authoredDiffuse && !boundDiffuse.empty())
				source.originalObserved |= boundDiffuse == path;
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
			result = headers->Read(path);
		const auto& meta = result.metadata;
		if (!result.valid || !MaterialSourceEligible(meta, result.bytes) || !bindDummy(meta.IsCubemap()))
			return false;
		std::scoped_lock lock(current->mutex);
		if (current->retired)
			return false;
		auto& source = current->sources[path];
		source.roles |= roles;
		source.header = HeaderState::Ready;
		source.eligible = true;
		source.ordinaryMaterial &= !direct;
		source.metadata = meta;
		source.bytes = result.bytes;
		source.substituted = true;
		source.touched = Clock::now();
		{
			std::scoped_lock history(substitutionMutex);
			substitutedPaths[path] |= roles;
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
			const auto now = Clock::now();
			// Never hold the observation lock across a complete world texture list.
			constexpr size_t slice = 64;
			for (size_t start = 0; start < paths.size(); start += slice) {
				std::scoped_lock lock(current->mutex);
				if (current->retired || (current->scope && current->scope != scope))
					return DiffuseSnapshot(paths.size());
				current->scope = scope;
				const size_t end = std::min(paths.size(), start + slice);
				for (size_t i = start; i < end; ++i) {
					const auto& path = paths[i];
					auto found = current->sources.find(path);
					if (found == current->sources.end()) {
						const bool shaderAsset = (path.starts_with(kNativeSnowAssetPrefix) || path == "shaders\\skin\\skin_detail_n.dds" || path == "shaders\\hair\\tangentshift.dds") && Util::IsValidGameAssetPath(path, "shaders", ".dds");
						if ((!Util::IsValidTexturePath(path) && !shaderAsset) || path.starts_with(kDummyPrefix))
							continue;
						found = current->sources.try_emplace(path).first;
					}
					auto& source = found->second;
					source.roles |= 1u;
					source.diffuseRequested = true;
					source.lastDiffuseRequest = now;
					source.touched = now;
					if (source.resident && !source.metadata.IsCubemap())
						result[i] = source.resident;
					else
						current->QueueResidency(path, source);
				}
			}
			return result;
		};
	}

	void Catalog::Pump(ID3D12Device* device, ID3D12CommandQueue* queue)
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current) return;
		{
			// Never stall the engine behind a decoder, the resolver or a driver call.
			std::unique_lock lock(current->mutex, std::try_to_lock);
			if (!lock || current->retired || current->scheduled) return;
			if (device && current->uploadDevice && current->uploadDevice.get() != device) {
				current->retired = true;
				lock.unlock();
				auto expected = current;
				state.compare_exchange_strong(expected, std::make_shared<State>(headers), std::memory_order_acq_rel);
				return;
			}
			if (device && !current->uploadDevice) current->uploadDevice.copy_from(device);
			const auto now = Clock::now();
			const bool trim = !current->residents.empty() && now - current->lastTrim >= std::chrono::milliseconds(100);
			const bool read = device && queue && !current->pendingResidency.empty() && now >= current->retryAfter;
			if (!read && !trim && current->pending.empty() && !current->activePreparations && !current->pendingBatches)
				return;
			current->scheduled = true;
		}
		const auto scheduler = DX12::GetTaskScheduler();
		winrt::com_ptr<ID3D12CommandQueue> retained;
		if (queue) retained.copy_from(queue);
		if (scheduler && scheduler->TrySubmit(DX12::TaskLane::TextureMetadata, [current, retained] {
			current->Service(retained.get());
		})) return;
		std::scoped_lock lock(current->mutex);
		current->scheduled = false;
		++current->rejectedJobs;
	}

	void Catalog::Reset()
	{
		// Retain the session's source identities, but let direct resources be
		// re-requested after an explicit load/reset rather than pinning old scenes.
		const auto old = state.exchange(std::make_shared<State>(headers), std::memory_order_acq_rel);
		if (old) {
			std::scoped_lock lock(old->mutex);
			old->retired = true;
		}
	}

	nlohmann::json Catalog::GetStreamingStatus() const
	{
		const auto current = state.load(std::memory_order_acquire);
		if (!current) return { { "active", false } };
		std::scoped_lock lock(current->mutex);
		return current->StreamingStatus();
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
				else if (source.metadata.IsCubemap() || !source.eligible)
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
		auto result = current->StreamingStatus();
		result.update(nlohmann::json{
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
			{ "phase", "batched_native_streaming" } });
		return result;
	}
}

#pragma once

#include "../NativeMaterials/MaterialPolicy.h"

#include <atomic>
#include <optional>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <functional>
#include <span>
#include <mutex>
#include <unordered_map>
#include <d3d12.h>
#include <winrt/base.h>
#include <nlohmann/json.hpp>

namespace RE { class BSShaderMaterial; class BSLightingShaderMaterialBase; class NiSourceTexture; class BSTextureSet; class BSGeometry; }

namespace NativeTextures
{
	// CPU descriptor and resource stay together for the lifetime of a material consumer.
	struct ResidentTexture
	{
		std::string path;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint32_t alphaMode = 0;
		uint32_t width = 0, height = 0, mips = 0, arraySize = 1;
		bool cube = false;
		uint64_t allocationBytes = 0;
		winrt::com_ptr<ID3D12Resource> resource;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptor;
	};

	void InstallMaterialSubstitution();
	/** @brief Recovers a substituted material override by the material and current dummy binding. */
	std::string OriginalMaterialSource(const RE::BSLightingShaderMaterialBase& material, const RE::NiSourceTexture* texture, uint32_t slot);
	struct AuthoredPbr
	{
		NativeMaterials::PbrParameters parameters;
		uint32_t features = 0;
	};
	std::optional<AuthoredPbr> GetAuthoredPbr(RE::BSTextureSet* set);
	struct LandscapeSource
	{
		std::array<std::string, 6> diffuse, normal, properties, height;
		std::array<NativeMaterials::PbrParameters, 6> pbr;
	};
	std::shared_ptr<const LandscapeSource> GetLandscapeSource(const RE::BSGeometry* geometry, const RE::BSShaderMaterial* material);
	unsigned DummyCount();
	unsigned DummyLogicalBytes();
	using DiffuseSnapshot = std::vector<std::shared_ptr<const ResidentTexture>>;
	using DiffuseResolver = std::function<DiffuseSnapshot(std::span<const std::string>, uint32_t)>;

	class Catalog
	{
	public:
		Catalog();
		~Catalog();

		/** @brief Captures authored paths while the engine owns the material. */
		void Observe(RE::BSShaderMaterial& material, uint32_t scope);

		/** @brief Schedules bounded DDS header inspection on the native executor. */
		void Pump(ID3D12Device* device, ID3D12CommandQueue* queue);

		// Called before a verified material-local binding is replaced; keep authored identity across scene resets.
		bool RecordSubstitution(const std::string& path, uint32_t roles, bool direct, const std::function<bool(bool cube)>& bindDummy);
		std::shared_ptr<const ResidentTexture> Acquire(std::string_view path) const;
		// Captures the current epoch, not the Catalog object or an engine pointer.
		DiffuseResolver CaptureDiffuseResolver() const;

		/** @brief Retires the current scene catalog without waiting for workers. */
		void Reset();

		/** @brief Reports native source discovery and verified substitution candidates. */
		nlohmann::json GetStatus() const;
		nlohmann::json GetStreamingStatus() const;

	private:
		struct HeaderCache;
		std::shared_ptr<HeaderCache> headers;
		struct State;
		std::atomic<std::shared_ptr<State>> state;
		std::atomic<uint64_t> substitutionRequests{ 0 };
		mutable std::mutex substitutionMutex;
		std::unordered_map<std::string, uint32_t> substitutedPaths;
	};
}

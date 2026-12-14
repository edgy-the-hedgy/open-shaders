#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>

namespace RE { class BSShaderMaterial; }

namespace NativeTextures
{
	class Catalog
	{
	public:
		Catalog();
		~Catalog();

		/** @brief Captures authored paths while the engine owns the material. */
		void Observe(RE::BSShaderMaterial& material, uint32_t scope);

		/** @brief Schedules bounded DDS header inspection on the native executor. */
		void Pump();

		/** @brief Retires the current scene catalog without waiting for workers. */
		void Reset();

		/** @brief Reports native source discovery and verified substitution candidates. */
		nlohmann::json GetStatus() const;

	private:
		struct State;
		std::atomic<std::shared_ptr<State>> state;
	};
}

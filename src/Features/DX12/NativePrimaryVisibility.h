#pragma once

#include "NativeCamera.h"
#include "DX12NativeAcceleration.h"
#include "Features/NativeComposite/NativeComposite.h"
#include "../NativeTextures/NativeTextures.h"
#include "../NativeRays/LightingInputs.h"

#include <atomic>
#include <memory>
#include <optional>

namespace DX12Native
{
	struct CharacterCasterFrame;

	// Full Native primary traversal of independently published static and dynamic geometry.
	class PrimaryVisibility
	{
	public:
		// Opportunistic nonblocking static visibility. Only Offer may publish an image.
		void PrefetchStatic(const NativeCameraSnapshot& camera, std::shared_ptr<const TopLevel> scene, DXGI_FORMAT format);
		void Offer(const GraphicsBackend& backend, std::shared_ptr<const NativeCameraSnapshot> camera,
			std::shared_ptr<const TopLevel> scene, std::shared_ptr<const CharacterCasterFrame> characters,
			DXGI_FORMAT format, uint32_t mode, NativeTextures::DiffuseResolver diffuse = {}, NativeRays::LightingInputs lighting = {});
		std::optional<NativeComposite::Output> Take(const NativeCameraSnapshot& camera, uint32_t mode);
		void Reset() { state.store({}, std::memory_order_release); }
		nlohmann::json GetStatus() const;

	private:
		struct State;
		std::atomic<std::shared_ptr<State>> state;
	};
}

#pragma once

#include "NativeCamera.h"
#include "DX12NativeAcceleration.h"
#include "Features/NativeComposite/NativeComposite.h"

#include <memory>
#include <optional>

namespace DX12Native
{
	// Owns the initial static-only Full Native diagnostic producer. No shadow or light inputs.
	class PrimaryVisibility
	{
	public:
		void Offer(const GraphicsBackend& backend, std::shared_ptr<const NativeCameraSnapshot> camera,
			std::shared_ptr<const TopLevel> scene, DXGI_FORMAT format, uint32_t mode);
		std::optional<NativeComposite::Output> Take(const NativeCameraSnapshot& camera, uint32_t mode);
		void Reset() { state.reset(); }

	private:
		struct State;
		std::shared_ptr<State> state;
	};
}

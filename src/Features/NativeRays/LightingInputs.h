#pragma once

#include <array>
#include <memory>

namespace NativeLLF { struct Frame; }

namespace NativeRays
{
	struct LightingInputs
	{
		std::shared_ptr<const NativeLLF::Frame> inventory;
		std::array<float, 4> sunDirection{ 0, 0, 1, 0 };
		std::array<float, 4> sunColor{};
		std::array<float, 4> ambient{ 0.035f, 0.035f, 0.035f, 0 };
		// Rows of the engine directional ambient transform, captured on the render thread.
		std::array<float, 4> ambientX{}, ambientY{}, ambientZ{};
		std::array<float, 4> skySunColor{};
		std::array<float, 4> skyUpper{}, skyLower{}, skyHorizon{};
		std::array<float, 4> fogNearColor{}, fogFarColor{}, fogParameters{};
	};
}

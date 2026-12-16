#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace NativeComposite
{
	enum class Semantic : uint8_t
	{
		SceneColor,
		Depth,
		MotionVectors,
		Count
	};

	enum class Composition : uint8_t
	{
		Replace,
		Additive
	};

	struct Extent
	{
		uint32_t width = 0;
		uint32_t height = 0;

		constexpr bool Valid() const { return width != 0 && height != 0; }
		constexpr bool operator==(const Extent&) const = default;
	};

	struct FrameIdentity
	{
		uint32_t frame = 0;
		uint64_t generation = 0;

		constexpr bool operator==(const FrameIdentity&) const = default;
	};

	// Native output must match its original camera and engine frame; never relabel a late image.
	constexpr bool MatchesDiagnostic(FrameIdentity offered, uint64_t offeredCamera, Extent offeredExtent,
		FrameIdentity expected, uint64_t expectedCamera, Extent expectedExtent)
	{
		return offered == expected && offeredCamera == expectedCamera && offeredExtent == expectedExtent;
	}

	struct TemporalParameters
	{
		float jitterX = 0, jitterY = 0; // FFX pixel offsets, not projection offsets.
		float nearPlane = 0, farPlane = 0, verticalFov = 0;
		float frameTimeMs = 0, preExposure = 1;
		std::array<float, 3> right{}, up{}, forward{}, position{};
	};

	struct FrameContext
	{
		uint32_t cell = 0;
		uintptr_t cameraState = 0;
		uint32_t upscaleMethod = 0;
		constexpr bool operator==(const FrameContext&) const = default;
	};

	constexpr bool ContextChanged(const std::optional<FrameContext>& previous, FrameContext next)
	{
		return previous && (previous->cameraState != next.cameraState || previous->upscaleMethod != next.upscaleMethod);
	}

	// Graphics frame counters wrap; ordering is only defined within half the counter range.
	constexpr bool FrameAfter(uint32_t frame, uint32_t previous)
	{
		const auto delta = frame - previous;
		return delta != 0 && delta < 0x80000000u;
	}

	class FrameTracker
	{
	public:
		/** @brief Invalidates all offers after a resource or scene transition. */
		void Invalidate()
		{
			++generation;
			lastFrame.reset();
		}

		/** @brief Admits one execution per frame and resource generation. */
		bool Enter(uint32_t frame)
		{
			if (lastFrame && !FrameAfter(frame, *lastFrame))
				return false;
			lastFrame = frame;
			return true;
		}

		/** @brief Allows a producer to offer a future boundary's output. */
		bool CanPublish(FrameIdentity identity) const
		{
			return identity.generation == generation && (!lastFrame || FrameAfter(identity.frame, *lastFrame));
		}

		/** @brief Returns the identity of the current resource epoch. */
		uint64_t Generation() const { return generation; }

	private:
		uint64_t generation = 1;
		std::optional<uint32_t> lastFrame;
	};

	enum class OutputState : uint8_t
	{
		Unavailable,
		Ready,
		Pending,
		Invalidated
	};

	/** @brief Classifies an offer without interpreting its pixel values or waiting for the GPU. */
	constexpr OutputState ClassifyOutput(FrameIdentity offered, FrameIdentity expected, bool hasResource, bool hasDependency, uint64_t completed, uint64_t required)
	{
		if (offered != expected)
			return OutputState::Invalidated;
		if (!hasResource)
			return OutputState::Unavailable;
		if (hasDependency && completed == UINT64_MAX)
			return OutputState::Invalidated;
		return hasDependency && completed < required ? OutputState::Pending : OutputState::Ready;
	}
}

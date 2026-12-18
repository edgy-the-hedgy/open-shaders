#pragma once

#include <algorithm>
#include <cstdint>

namespace NativeGeometry
{
	enum class Placement : uint8_t { Unknown, Actor, Fixed, Live };
	inline constexpr uint32_t kSceneOwnerDepth = 64;

	struct AcquisitionWindow
	{
		uint32_t frame = 0, admitted = 0, deferred = 0;
		uint64_t bytes = 0;

		bool Admit(uint32_t current, uint64_t size, uint32_t capacity, unsigned stage)
		{
			if (frame != current)
				*this = { current };
			constexpr uint64_t kBytesPerWorker = 512u * 1024u;
			constexpr unsigned kMaxStage = 8;
			const auto divisor = 1u + std::min(stage, kMaxStage);
			const auto limit = std::max(1u, capacity / divisor);
			const auto allowance = limit * kBytesPerWorker;
			// A mesh larger than the slice must still make progress on an empty frame.
			if (admitted && (admitted >= limit || bytes >= allowance || size > allowance - bytes)) {
				++deferred;
				return false;
			}
			++admitted;
			bytes += size;
			return true;
		}
	};
}

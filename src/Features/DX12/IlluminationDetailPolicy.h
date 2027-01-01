#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string>
#include <vector>

namespace DX12Native
{
	/** @brief What the primary rays of recent frames showed of one texture. */
	struct DetailView
	{
		/** @brief Sampled pixels that the texture covers. */
		float pixels = 0;
		/** @brief Texels per UV unit that the closest pixel resolves, or zero when unknown. */
		uint32_t side = 0;
	};

	/** @brief A texture that wants a sharp copy. */
	struct DetailCandidate
	{
		const std::string* path;
		float score;
		uint32_t side;
		float pixels = 0;
	};

	/** @brief Put the textures that fill the screen first, so hidden rooms only use the space they leave. */
	inline void RankDetail(std::vector<DetailCandidate>& candidates)
	{
		std::ranges::sort(candidates, [](const auto& a, const auto& b) {
			if (a.pixels != b.pixels)
				return a.pixels > b.pixels;
			return a.score > b.score || (a.score == b.score && *a.path < *b.path);
		});
	}

	/** @brief Favour a texture that already has its size, so two similar surfaces do not trade places while the camera moves. */
	[[nodiscard]] constexpr float HoldDetail(float pixels, uint32_t wanted, uint32_t loaded)
	{
		constexpr float kHoldGain = 2.f;
		return loaded >= wanted ? pixels * kHoldGain : pixels;
	}

	/** @brief Rank what left the view behind everything on screen, and by the area it last covered. */
	[[nodiscard]] constexpr float RememberDetail(float pixels)
	{
		constexpr float kUnseenScale = 1e-6f;
		return pixels >= 1.f ? pixels * kUnseenScale : pixels;
	}

	/** @brief Keep a loaded copy that is one step too large, and any copy of a surface behind the camera, so turning does not reload it. */
	[[nodiscard]] constexpr uint32_t SettleDetail(uint32_t wanted, uint32_t loaded, bool seen)
	{
		return loaded == wanted * 2 || (!seen && loaded > wanted) ? loaded : wanted;
	}

	/** @brief Split the detail tiles into one pool per texture size. */
	class DetailPools
	{
	public:
		static constexpr uint32_t kNoTile = UINT32_MAX;

		/** @brief Give each size half of the remaining tiles and the smallest size all of the rest. */
		DetailPools(uint32_t first, uint32_t tiles, uint32_t largestSide, uint32_t tileSide) :
			largest(largestSide), smallest(tileSide * 2)
		{
			for (auto side = largest; side >= smallest; side /= 2) {
				const auto stride = (side / tileSide) * (side / tileSide);
				const auto slots = (side == smallest ? tiles : tiles / 2) / stride;
				pools.push_back({ first, stride, slots - slots / kSpareShare, std::vector<uint32_t>(slots) });
				first += slots * stride;
				tiles -= slots * stride;
			}
		}

		/** @brief Count a texture at the requested size or the next smaller one with space. Zero means no space is left. */
		[[nodiscard]] uint32_t Admit(uint32_t side)
		{
			for (side = std::min(side, largest); side >= smallest; side /= 2) {
				auto& pool = At(side);
				if (pool.available) {
					--pool.available;
					return side;
				}
			}
			return 0;
		}

		/** @brief Keep an admitted texture in the slot it already owns. */
		void Claim(uint32_t tile) { *Slot(tile) = kTaken; }

		/** @brief Mark a slot that still shows an older copy. New copies take free slots first, then the highest rank. */
		void Avoid(uint32_t tile, uint32_t rank)
		{
			if (auto* slot = Slot(tile); *slot == kFree)
				*slot = rank + 1;
		}

		/** @brief Return a slot for an admitted texture. */
		[[nodiscard]] uint32_t Allocate(uint32_t side)
		{
			auto& pool = At(side);
			auto slot = std::ranges::find(pool.slots, kFree);
			if (slot == pool.slots.end())
				slot = std::ranges::max_element(pool.slots, {}, [](uint32_t state) { return state == kTaken ? kFree : state; });
			if (slot == pool.slots.end() || *slot == kTaken)
				return kNoTile;
			*slot = kTaken;
			return pool.start + uint32_t(slot - pool.slots.begin()) * pool.stride;
		}

		/** @brief Report whether an avoided slot still holds its older copy. */
		[[nodiscard]] bool Kept(uint32_t tile)
		{
			const auto state = *Slot(tile);
			return state != kFree && state != kTaken;
		}

	private:
		static constexpr uint32_t kFree = 0, kTaken = UINT32_MAX;
		// Empty slots let a replacement load next to the copy that is still on screen.
		static constexpr uint32_t kSpareShare = 8;
		struct Pool
		{
			uint32_t start, stride, available;
			std::vector<uint32_t> slots;
		};

		Pool& At(uint32_t side) { return pools[std::countr_zero(largest / side)]; }
		uint32_t* Slot(uint32_t tile)
		{
			const auto pool = std::ranges::find_if(pools, [&](const auto& entry) { return tile - entry.start < entry.slots.size() * entry.stride; });
			return &pool->slots[(tile - pool->start) / pool->stride];
		}

		uint32_t largest, smallest;
		std::vector<Pool> pools;
	};
}

#pragma once

#include "../NativeRays/LightingInputs.h"
#include "../Skylighting.h"
#include "NativeCamera.h"
#include "NativeResourceUpload.h"
#include "Features/NativeComposite/NativeComposite.h"
#include "VideoMemoryBudget.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <directx/d3dx12.h>
#include <optional>
#include <utility>

namespace DX12Native
{
	struct WeatherFieldConstants
	{
		std::array<int32_t, 4> center{}, shift{}; // w holds depth map count and full reset, respectively
		std::array<uint32_t, 4> shape{};         // side, packed ring origin, first slice, slice count
		std::array<float, 4> direction{};        // direction to sky and world units per probe
		std::array<float, 4> overhead{};         // center and width of last zenith capture
	};

	// Only publish the new scroll origin and sample sequence after successful submission.
	// All writes execute on the visibility queue. Each submitted frame retains its buffer.
	struct NativeWeatherField
	{
		winrt::com_ptr<ID3D12Resource> buffer;
		uint64_t bytes = 0;
		uint32_t capacity = 0, scope = 0, sequence = 0, slice = 0;
		uint32_t lastCapture = 0, lastUpdate = 0, warmup = 0;
		std::optional<uint32_t> lastAllocationAttempt;
		float zenith = 0;
		WeatherFieldConstants previous{};
		std::optional<NativeComposite::FrameIdentity> identity;

		uint32_t Reserve(ID3D12Device* device, uint64_t tracked, uint32_t requested)
		{
			if (capacity >= requested) return requested;
			const auto limit = VideoMemoryBudget{}.Query(device, tracked).effectiveBytes;
			for (auto n = requested; n > capacity && n >= 64u; n -= 64u) {
				// Two (2N)^2 depth images followed by N x N x N/2 packed probes.
				const auto desc = CD3DX12_RESOURCE_DESC::Buffer(4ull * n * n * (8u + n / 2u),
					D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (!allocation || limit <= tracked || allocation > limit - tracked) continue;
				try {
					auto next = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc,
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeMaterials::WeatherField");
					buffer = std::move(next);
					bytes = allocation;
					identity.reset();
					capacity = n;
					break;
				} catch (const std::exception&) {
					// Under pressure retain the last usable resolution.
				}
			}
			return capacity;
		}

		WeatherFieldConstants Prepare(ID3D12Device* device, uint64_t tracked, const NativeRays::WeatherFieldConfig& config,
			const NativeCameraSnapshot& camera, uint32_t sceneScope)
		{
			WeatherFieldConstants field;
			const uint32_t frame = uint32_t(camera.identity.frame);
			// Throttle failed allocations even when the smallest grid did not fit.
			auto n = std::min(capacity, config.side);
			if (capacity < config.side && (!lastAllocationAttempt || frame - *lastAllocationAttempt >= 120u)) {
				lastAllocationAttempt = frame;
				n = Reserve(device, tracked, config.side);
			}
			if (!n || !buffer) return field;
			const auto depth = n / 2u;
			const float cell = config.width / float(n);
			const auto& p = camera.entry.posAdjust;
			field.shape[0] = n;
			field.center = { int32_t(std::round(p.x / cell)), int32_t(std::round(p.y / cell)),
				int32_t(std::round(p.z / cell)), 0 };
			const bool reset = !identity || scope != sceneScope || identity->generation != camera.identity.generation ||
				camera.identity.frame - identity->frame > 1u || (!camera.historyValid && *identity != camera.identity) ||
				previous.shape[0] != n || previous.direction[3] != cell || zenith != config.maxZenith;
			bool moved = false;
			for (int i = 0; i < 3; ++i) {
				field.shift[i] = field.center[i] - previous.center[i];
				moved |= field.shift[i] != 0;
				// Wrap once on the CPU. The shader needs one conditional subtraction
				// per axis instead of a division for every tap of the trilinear filter.
				const auto dim = int32_t(i == 2 ? depth : n);
				const auto wrapped = (field.center[i] % dim + dim) % dim;
				field.shape[1] |= uint32_t(wrapped) << (8 * i);
			}
			field.shift[3] = reset;
			if (reset) {
				slice = sequence = 0;
				warmup = 15u; // Same confidence ramp as the visibility sampler.
			}
			const bool full = moved || warmup != 0u;
			const bool capture = reset || moved || (frame != lastCapture &&
				(full || frame - lastCapture >= config.captureInterval));
			field.direction = previous.direction;
			field.overhead = previous.overhead;
			if (capture) {
				const bool overhead = reset || moved || sequence % Skylighting::ZENITH_INTERVAL == 0u;
				field.center[3] = overhead ? 2 : 1;
				if (overhead) field.overhead = { p.x, p.y, p.z, Skylighting::ZENITH_OCCLUSION_EXTENT };
				const auto sample = [i = sequence++](double step) { return float(std::fmod(0.5 + i * step, 1.0)); };
				const float radius = std::sqrt(sample(0.245122333753)) * std::sin(config.maxZenith);
				const float angle = 6.28318530718f * sample(0.430159709002);
				field.direction = { radius * std::cos(angle), radius * std::sin(angle),
					std::sqrt(std::max(0.f, 1.f - radius * radius)), cell };
				lastCapture = frame;
			}
			if (capture && (full || config.slices < depth || frame - lastUpdate >= config.updateInterval)) {
				if (warmup) --warmup;
				field.shape[2] = full ? 0u : slice;
				field.shape[3] = full ? depth : std::clamp(config.slices, 1u, depth - slice);
				slice = (field.shape[2] + field.shape[3]) % depth;
				lastUpdate = frame;
			}
			identity = camera.identity;
			scope = sceneScope;
			zenith = config.maxZenith;
			previous = field;
			return field;
		}
	};
}

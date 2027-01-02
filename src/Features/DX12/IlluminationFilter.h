#pragma once

#include "IlluminationSettings.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <d3d12.h>
#include <memory>
#include <winrt/base.h>

namespace globals
{
	struct FrameBuffer;
}

namespace DX12Native
{
	namespace Shaders
	{
		struct Bytecode;
	}

	/** @brief Mirrors IlluminationReceiver::FilterSettings for both reconstruction paths. */
	struct IlluminationFilterConstants
	{
		DX12::NativeFilterSettings settings;
		float sampleScale;
		int32_t traceStep;
	};
	static_assert(sizeof(IlluminationFilterConstants) == 32);

	/** @brief Sampling and reconstruction parameters for a shared receiver grid. */
	struct IlluminationFilterInputs
	{
		ID3D12Resource* receivers;           // Six layers, NON_PIXEL_SHADER_RESOURCE.
		ID3D12Resource *diffuse, *specular;  // UAV, with receiver class and coverage in alpha.
		ID3D12Resource* distances;           // Zero for a miss or hole, negative lengths for bounce contributions, folded GI direction in zw.
		uint32_t frame, scope, signals, checker;
		uint32_t resetSignals;
		uint32_t quarter;
		const DX12::IlluminationSettings* settings;
		const globals::FrameBuffer* camera = nullptr;
		ID3D12Resource* counters = nullptr;
		bool telemetry = false;
		uint32_t bounces = 0;
		uint32_t activeSignals = kHitSignals;  // Includes raw channels that bypass reconstruction.

		/** @brief The second moment of a surviving contribution grows with the inverse survival probability. */
		IlluminationFilterConstants Filter(const DX12::NativeFilterSettings& tuning, uint32_t signal) const
		{
			const int32_t stride = (quarter & signal) ? int32_t(kIlluminationScale) : 1;
			const uint32_t visibility = (bounces & kDirectBounce) ? 1u : BounceDivisor(bounces, kHitShadows);
			const float scale = signal == kHitAO ? std::round(settings->aoRadius) :
			                                       std::sqrt(float(std::max(BounceDivisor(bounces, signal), visibility)));
			return { tuning, scale, (checker & signal) ? -stride : stride };
		}

		/** @brief World projection jitter in NDC from the receiver's immutable camera. */
		std::pair<float, float> Jitter() const;
	};

	/** @brief Back off allocation failures while keeping incompatible configurations disabled until changed. */
	struct FilterRetry
	{
		struct Variant
		{
			uint32_t signals, checker = 0, quarter = 0;
			bool operator==(const Variant&) const = default;
		};

		/** @brief Allow a different configuration immediately. */
		bool Blocked(Variant requested);
		/** @brief Record the active exception without throwing from a fallback path. */
		void Fail(Variant requested, const char* fallback) noexcept;

	private:
		Variant failed{};
		uint32_t memoryFailures = 0;
		int64_t retryAfter = 0;
	};

	/** @brief Shared descriptor layout and shader loader for reconstruction passes. */
	struct IlluminationFilter
	{
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;

		void Load(ID3D12Device* device, UINT srvs, UINT uavs, UINT words, const Shaders::Bytecode& program, const wchar_t* name);
	};
}

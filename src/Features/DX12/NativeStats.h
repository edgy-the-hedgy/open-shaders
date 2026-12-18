#pragma once

#include <Windows.h>

#include "VideoMemoryBudget.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <Psapi.h>
#include <directx/d3dx12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace DX12Native::Stats
{
	// Latest completed intervals, not sums across overlapping worker threads or queues.
	inline std::atomic<double> captureMs{}, opaqueMs{}, publishMs{}, preUpscaleMs{}, frameMs{};
	inline std::atomic<double> staticBuildMs{ -1.0 }, actorBuildMs{ -1.0 }, moverBuildMs{ -1.0 };
	inline std::atomic<uint64_t> privateBytes{}, workingSet{}, peakPrivate{}, peakWorkingSet{};
	inline std::atomic<uint64_t> localUsage{}, localBudget{}, peakLocal{}, availableBytes{};
	inline std::atomic<uint64_t> built{}, discarded{}, refits{};

	inline void SampleMemory(ID3D12Device* device)
	{
		static std::atomic<int64_t> next{};
		static std::mutex mutex;
		static VideoMemoryBudget budget;
		const auto now = Util::GetQpcTicks(), frequency = Util::GetQpcFrequency();
		if (!frequency || now < next.load(std::memory_order_relaxed))
			return;
		std::unique_lock lock(mutex, std::try_to_lock);
		if (!lock || now < next.load(std::memory_order_relaxed))
			return;
		next.store(Util::QpcDeadlineAfterMs(now, frequency, 500u), std::memory_order_relaxed);
		PROCESS_MEMORY_COUNTERS_EX counters{};
		counters.cb = sizeof(counters);
		if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))) {
			privateBytes = counters.PrivateUsage;
			workingSet = counters.WorkingSetSize;
			peakWorkingSet = counters.PeakWorkingSetSize;
			peakPrivate = std::max<uint64_t>(peakPrivate.load(), counters.PrivateUsage);
			TracyPlot("DX12.Memory.PrivateBytes", int64_t(counters.PrivateUsage));
			TracyPlot("DX12.Memory.WorkingSet", int64_t(counters.WorkingSetSize));
			TracyPlot("DX12.Memory.PeakCommit", int64_t(counters.PeakPagefileUsage));
		}
		const auto info = budget.Query(device, 0);
		localUsage = info.localUsage;
		localBudget = info.localBudget;
		availableBytes = info.effectiveBytes;
		peakLocal = std::max(peakLocal.load(), info.localUsage);
		TracyPlot("DX12.Memory.LocalUsage", int64_t(info.localUsage));
		TracyPlot("DX12.Memory.LocalBudget", int64_t(info.localBudget));
		TracyPlot("DX12.Memory.PeakSampledLocal", int64_t(peakLocal.load()));
	}

	// A pre-FG interval is measured once per engine frame, never per generated present.
	inline void ObserveFrame(uint32_t frame)
	{
		static thread_local uint32_t previous = UINT32_MAX;
		static thread_local int64_t previousFrameTicks = 0;
		if (previous == frame)
			return;
		const auto now = Util::GetQpcTicks();
		if (previousFrameTicks && frame - previous == 1u) {
			const double ms = Util::QpcElapsedUs(previousFrameTicks, now, Util::GetQpcFrequency()) / 1000.0;
			frameMs.store(ms, std::memory_order_relaxed);
			TracyPlot("DX12.PreFG.FrameMs", ms);
		} else {
			frameMs.store(0.0, std::memory_order_relaxed);
		}
		previous = frame;
		previousFrameTicks = now;
	}

	struct EngineInterval
	{
		std::atomic<double>& destination;
		const char* plot;
		int64_t start;

		EngineInterval(std::atomic<double>& target, const char* name, bool enabled) :
			destination(target), plot(name), start(enabled ? Util::GetQpcTicks() : 0) {}
		~EngineInterval()
		{
			if (!start)
				return;
			const double ms = Util::QpcElapsedUs(start, Util::GetQpcTicks(), Util::GetQpcFrequency()) / 1000.0;
			destination.store(ms, std::memory_order_relaxed);
			TracyPlot(plot, ms);
		}
	};

	// Owned by the same submission slot as the allocator. No polling loop,
	// extra queue signal or CPU fence wait is required to read this timeline.
	template <UINT Count = 2>
	struct GpuTimeline
	{
		winrt::com_ptr<ID3D12QueryHeap> heap;
		winrt::com_ptr<ID3D12Resource> readback;
		uint64_t frequency = 0;
		bool attempted = false;

		void Initialize(ID3D12Device* device, ID3D12CommandQueue* queue)
		{
			if (attempted)
				return;
			attempted = true;
			const D3D12_QUERY_HEAP_DESC desc{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Count, 0 };
			const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(Count * sizeof(uint64_t));
			const auto props = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
			if (FAILED(queue->GetTimestampFrequency(&frequency)) || !frequency ||
				FAILED(device->CreateQueryHeap(&desc, IID_PPV_ARGS(heap.put()))) ||
				FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &buffer,
					D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.put())))) {
				heap = nullptr;
				return;
			}
			heap->SetName(L"FullNative::Timestamps");
			readback->SetName(L"FullNative::TimestampReadback");
		}

		void Mark(ID3D12GraphicsCommandList* commands, UINT index = 0) const
		{
			if (heap)
				commands->EndQuery(heap.get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
		}

		void Finish(ID3D12GraphicsCommandList* commands) const
		{
			if (!heap)
				return;
			Mark(commands, Count - 1);
			commands->ResolveQueryData(heap.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, Count, readback.get(), 0);
		}

		template <class Report>
		bool ReadRetired(Report report) const
		{
			if (!heap)
				return false;
			const D3D12_RANGE read{ 0, Count * sizeof(uint64_t) }, written{};
			void* data = nullptr;
			if (FAILED(readback->Map(0, &read, &data)))
				return false;
			const auto* ticks = static_cast<const uint64_t*>(data);
			const bool valid = std::is_sorted(ticks, ticks + Count);
			if (valid)
				report([&](UINT start, UINT end) { return double(ticks[end] - ticks[start]) * 1000.0 / double(frequency); });
			readback->Unmap(0, &written);
			return valid;
		}

		void ReportBatch(std::atomic<double>& lastMs, [[maybe_unused]] const char* name) const
		{
			ReadRetired([&](auto elapsed) {
				const double ms = elapsed(0u, Count - 1);
				lastMs.store(ms, std::memory_order_relaxed);
				TracyPlot(name, ms);
			});
		}
	};
}

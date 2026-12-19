// Runtime upscaler DLL path (falls back to the host SDK on any failure). Split
// into its own file per the LightLimitFix/*.cpp convention -- these are FidelityFX methods.

#include "../FidelityFX.h"
#include "Utils/Game.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <directx/d3dx12.h>
#include <format>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>

#include "../../../GpuPass.h"
#include "../../../State.h"
#include "../../ReverseZ.h"
#include "../../Upscaling.h"
#include "../../DX12/DX12Control.h"
#include "../../DX12/DX12NativeScene.h"
#include "../../DX12/DX12GpuRetirement.h"
#include "../../NativeComposite/NativeComposite.h"
#include "../DX12SwapChain.h"
#include "../RuntimeUpscalerPolicy.h"
#include "Utils/SehGuard.h"

extern ffxFunctions ffxModule;

// Defined in FidelityFX.cpp; used by UpscaleRegion's host-FSR3 fallback path below.
FfxResource ffxGetResource(ID3D11Resource* dx11Resource, wchar_t const* ffxResName, FfxResourceStates state = FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);

namespace
{
	constexpr uint32_t kAmdVendorId = 0x1002u;
	constexpr uint32_t kRuntimePreferredVersion = 0;
	constexpr uint32_t kMaxUpscalerMajorMinor = 0x3FFu;
	constexpr uint32_t kMaxUpscalerPatch = 0xFFFu;

	enum class D3D11IdleFenceResult : uint8_t
	{
		Ready,
		Pending,
		Failed
	};

	void ReleaseD3D11IdleFence(ID3D11Query*& a_query)
	{
		if (!a_query)
			return;

		a_query->Release();
		a_query = nullptr;
	}

	D3D11IdleFenceResult BeginOrPollD3D11IdleFence(ID3D11DeviceContext* a_context, ID3D11Query*& a_query)
	{
		if (!a_context) {
			ReleaseD3D11IdleFence(a_query);
			return D3D11IdleFenceResult::Ready;
		}

		const auto pollFence = [&]() {
			BOOL completed = FALSE;
			const HRESULT dataResult = a_context->GetData(a_query, &completed, sizeof(completed), 0);
			if (dataResult == S_OK && completed) {
				ReleaseD3D11IdleFence(a_query);
				return D3D11IdleFenceResult::Ready;
			}

			if (dataResult == S_FALSE || dataResult == S_OK)
				return D3D11IdleFenceResult::Pending;

			ReleaseD3D11IdleFence(a_query);
			return D3D11IdleFenceResult::Failed;
		};

		if (a_query)
			return pollFence();

		ID3D11Device* device = nullptr;
		a_context->GetDevice(&device);
		if (!device) {
			a_context->Flush();
			return D3D11IdleFenceResult::Ready;
		}

		D3D11_QUERY_DESC queryDesc{};
		queryDesc.Query = D3D11_QUERY_EVENT;

		const HRESULT createResult = device->CreateQuery(&queryDesc, &a_query);
		device->Release();

		if (FAILED(createResult) || !a_query) {
			a_context->Flush();
			return D3D11IdleFenceResult::Failed;
		}

		a_context->End(a_query);
		a_context->Flush();
		return pollFence();
	}

	bool UseSplitPerEyeFSRContexts()
	{
		return globals::game::isVR;
	}

	bool TryGetTexture2DDesc(ID3D11Resource* a_resource, D3D11_TEXTURE2D_DESC& a_outDesc)
	{
		if (!a_resource)
			return false;

		winrt::com_ptr<ID3D11Texture2D> texture;
		if (FAILED(a_resource->QueryInterface(IID_PPV_ARGS(texture.put()))))
			return false;

		texture->GetDesc(&a_outDesc);
		return true;
	}

	bool TryGetCurrentAdapterDesc(DXGI_ADAPTER_DESC& a_outDesc)
	{
		if (!globals::d3d::device)
			return false;

		winrt::com_ptr<IDXGIDevice> dxgiDevice;
		if (FAILED(globals::d3d::device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))))
			return false;

		winrt::com_ptr<IDXGIAdapter> adapter;
		if (FAILED(dxgiDevice->GetAdapter(adapter.put())))
			return false;

		a_outDesc = {};
		if (FAILED(adapter->GetDesc(&a_outDesc)))
			return false;

		return true;
	}

	std::string UpscalerVersionToString(uint32_t a_version)
	{
		const uint32_t major = (a_version >> 22) & 0x3FFu;
		const uint32_t minor = (a_version >> 12) & 0x3FFu;
		const uint32_t patch = a_version & 0xFFFu;
		return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
	}

	const std::string& PendingFsrDispatchLabel()
	{
		static const std::string label = "Pending FSR dispatch";
		return label;
	}

	const std::string& HostFsrFallbackLabel()
	{
		static const std::string label = std::format("{} fallback", FidelityFX::GetHostFsrSdkLabel());
		return label;
	}

	uint32_t RuntimeProviderVersion(const std::string& a_name)
	{
		for (size_t start = 0; start < a_name.size(); ++start) {
			const char* cursor = a_name.data() + start;
			const char* end = a_name.data() + a_name.size();
			std::array<uint32_t, 3> parts{};
			bool valid = true;
			for (size_t i = 0; i < parts.size(); ++i) {
				const auto result = std::from_chars(cursor, end, parts[i]);
				if (result.ec != std::errc{} || (i < parts.size() - 1 && (result.ptr == end || *result.ptr != '.'))) {
					valid = false;
					break;
				}
				cursor = result.ptr + (i < parts.size() - 1 ? 1 : 0);
			}
			if (valid && parts[0] <= kMaxUpscalerMajorMinor && parts[1] <= kMaxUpscalerMajorMinor && parts[2] <= kMaxUpscalerPatch)
				return FFX_UPSCALER_MAKE_VERSION(parts[0], parts[1], parts[2]);
		}
		return 0;
	}

	std::string RuntimeProviderDisplayName(uint64_t a_providerId, const std::string& a_providerName)
	{
		if (!a_providerName.empty())
			return a_providerName;
		if (a_providerId != 0)
			return std::format("id 0x{:X}", a_providerId);

		return {};
	}

	ffxReturnCode_t QueryRuntimeProvider(ffxContext* a_context, ffxQueryDescHeader* a_query)
	{
		ffxReturnCode_t result = FFX_API_RETURN_ERROR;
		DWORD faultCode = 0;
		if (!Util::SehGuarded([&] { result = ffxModule.Query(a_context, a_query); }, &faultCode))
			throw std::runtime_error(std::format("Runtime provider query faulted (exception 0x{:08X})", static_cast<uint32_t>(faultCode)));
		return result;
	}

	bool QueryRuntimeUpscalerUpgrade(ID3D12Device* a_device, std::string& a_reason)
	{
		if (!a_device || !ffxModule.Query) {
			a_reason = "Runtime upgrade requires an available DX12 device and FidelityFX query API.";
			return false;
		}

		uint64_t versionCount = 0;
		ffxQueryDescGetVersions countQuery{};
		countQuery.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
		countQuery.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		countQuery.device = a_device;
		countQuery.outputCount = &versionCount;

		auto countResult = QueryRuntimeProvider(nullptr, &countQuery.header);
		if (countResult != FFX_API_RETURN_OK) {
			a_reason = std::format("Runtime provider query failed (code {}).", static_cast<uint32_t>(countResult));
			return false;
		}
		if (versionCount == 0) {
			a_reason = "Runtime upgrade requires a compatible provider; none were reported for the active device.";
			return false;
		}

		std::vector<const char*> versionNames(versionCount, nullptr);

		uint64_t returnedVersionCount = versionCount;
		ffxQueryDescGetVersions versionsQuery{};
		versionsQuery.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
		versionsQuery.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		versionsQuery.device = a_device;
		versionsQuery.outputCount = &returnedVersionCount;
		versionsQuery.versionNames = versionNames.data();

		auto versionsResult = QueryRuntimeProvider(nullptr, &versionsQuery.header);
		if (versionsResult != FFX_API_RETURN_OK) {
			a_reason = std::format("Runtime provider enumeration failed (code {}).", static_cast<uint32_t>(versionsResult));
			return false;
		}

		const auto resultCount = std::min<size_t>(versionNames.size(), returnedVersionCount);

		for (size_t i = 0; i < resultCount; ++i) {
			const std::string versionName = versionNames[i] ? versionNames[i] : "";
			if (RuntimeProviderVersion(versionName) > FidelityFX::Fsr3Version)
				return true;
		}

		a_reason = "Runtime upgrade requires a provider reporting a version newer than the host FSR3 SDK. The active runtime, GPU and driver did not report an identifiable newer version.";
		return false;
	}

	ffxReturnCode_t CreateRuntimeUpscalerContext(ffx::Context& a_context,
		ffx::CreateContextDescUpscale& a_createDesc, ffx::CreateBackendDX12Desc& a_backendDesc,
		uint32_t a_requestedVersion)
	{
		a_context = nullptr;
		a_createDesc.header.pNext = &a_backendDesc.header;
		a_backendDesc.header.pNext = nullptr;
		ffx::CreateContextDescUpscaleVersion versionDesc{};
		if (a_requestedVersion != kRuntimePreferredVersion) {
			versionDesc.version = a_requestedVersion;
			a_backendDesc.header.pNext = &versionDesc.header;
		}

		ffxReturnCode_t result = FFX_API_RETURN_ERROR;
		DWORD faultCode = 0;
		if (!Util::SehGuarded([&] { result = ffxModule.CreateContext(&a_context, &a_createDesc.header, nullptr); }, &faultCode))
			throw std::runtime_error(std::format("Runtime context creation faulted (exception 0x{:08X})", static_cast<uint32_t>(faultCode)));
		if (result != FFX_API_RETURN_OK && a_context && ffxModule.DestroyContext) {
			if (!Util::SehGuarded([&] { (void)ffxModule.DestroyContext(&a_context, nullptr); }, &faultCode))
				throw std::runtime_error(std::format("Failed runtime context cleanup faulted (exception 0x{:08X})", static_cast<uint32_t>(faultCode)));
			a_context = nullptr;
		}
		return result == FFX_API_RETURN_OK && !a_context ? FFX_API_RETURN_ERROR : result;
	}

	D3D11_TEXTURE2D_DESC MakeSharedTextureDesc(const D3D11_TEXTURE2D_DESC& a_sourceDesc, uint32_t a_width, uint32_t a_height, UINT a_bindFlags)
	{
		D3D11_TEXTURE2D_DESC desc = a_sourceDesc;
		desc.Width = a_width;
		desc.Height = a_height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.SampleDesc.Count = 1;
		desc.SampleDesc.Quality = 0;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.CPUAccessFlags = 0;
		desc.BindFlags = a_bindFlags;
		desc.MiscFlags = 0;
		return desc;
	}

	bool SameTextureDesc(const D3D11_TEXTURE2D_DESC& a_left, const D3D11_TEXTURE2D_DESC& a_right)
	{
		return a_left.Width == a_right.Width &&
		       a_left.Height == a_right.Height &&
		       a_left.MipLevels == a_right.MipLevels &&
		       a_left.ArraySize == a_right.ArraySize &&
		       a_left.Format == a_right.Format &&
		       a_left.SampleDesc.Count == a_right.SampleDesc.Count &&
		       a_left.SampleDesc.Quality == a_right.SampleDesc.Quality &&
		       a_left.Usage == a_right.Usage &&
		       a_left.BindFlags == a_right.BindFlags &&
		       a_left.CPUAccessFlags == a_right.CPUAccessFlags &&
		       a_left.MiscFlags == a_right.MiscFlags;
	}

	template <size_t N>
	void DeleteWrappedResourceArray(WrappedResource* (&a_resources)[N])
	{
		for (auto*& resource : a_resources) {
			delete resource;
			resource = nullptr;
		}
	}
}

FidelityFX::~FidelityFX()
{
	ReleaseRuntimeUpscalerResourcesForRelatch();
	ResetFSRIdleFence();
}

void FidelityFX::ResetFSRIdleFence()
{
	ReleaseD3D11IdleFence(pendingFSRResourceFreeIdleFence);
	pendingRuntimeTeardownD3D11FenceValue = 0;
	pendingRuntimeTeardownD3D12FenceValue = 0;
}

void FidelityFX::WaitForHostFsrIdle()
{
	// Bounded poll before ffxFsr3ContextDestroy -- the GPU may still have in-flight FSR3
	// work referencing the context being torn down.
	const ULONGLONG waitStart = GetTickCount64();
	while (true) {
		const auto result = BeginOrPollD3D11IdleFence(globals::d3d::context, pendingFSRResourceFreeIdleFence);
		if (result != D3D11IdleFenceResult::Pending)
			break;

		if (GetTickCount64() - waitStart >= 5000)
			break;

		Sleep(1);
	}
}

const std::string& FidelityFX::GetHostFsrSdkLabel()
{
	static const std::string label = std::format("Host FSR3 SDK {}", UpscalerVersionToString(Fsr3Version));
	return label;
}

const std::string& FidelityFX::GetRuntimeUpscalerLastFramePathLabel() const
{
	if (!runtimeUpscalerLastFramePathValid)
		return PendingFsrDispatchLabel();

	switch (runtimeUpscalerLastFramePath) {
	case RuntimeUpscalerFramePath::kHostFsr31:
		return GetHostFsrSdkLabel();
	case RuntimeUpscalerFramePath::kRuntimeFsr31:
	case RuntimeUpscalerFramePath::kRuntimeUpgrade:
		return runtimeUpscalerLastFrameProviderName;
	case RuntimeUpscalerFramePath::kHostFsr31Fallback:
		return HostFsrFallbackLabel();
	case RuntimeUpscalerFramePath::kInactive:
	default:
		return PendingFsrDispatchLabel();
	}
}

const std::string& FidelityFX::GetDisplayedFsrPathLabel() const
{
	return GetRuntimeUpscalerLastFramePathLabel();
}

std::string FidelityFX::GetRuntimeUpscalerProviderName() const
{
	return RuntimeProviderDisplayName(runtimeUpscalerProviderMatchedVersionId, runtimeUpscalerProviderMatchedVersionName);
}

void FidelityFX::ResetRuntimeUpscalerTracking(bool a_invalidateProviderCache)
{
	runtimeFallbackResetDispatchesRemaining = 0;
	runtimeUpscalerLastFramePathValid = false;
	runtimeUpscalerLastFrameIndex = 0;
	runtimeUpscalerLastFramePath = RuntimeUpscalerFramePath::kInactive;
	runtimeUpscalerLastFrameProviderName.clear();

	if (!a_invalidateProviderCache)
		return;

	runtimeUpscalerProviderMatchedVersionId = 0;
	runtimeUpscalerProviderMatchedVersionName.clear();
}

void FidelityFX::LatchRuntimeUpscalerFailure()
{
	if (runtimeUpscalerFailureLatched)
		return;

	runtimeUpscalerFailureLatched = true;
	if (!runtimeUpscalerQuarantined)
		runtimeUpgradeUnavailableReason += " Runtime upscaler failed this session; using host FSR3 fallback.";
}

void FidelityFX::QuarantineRuntimeUpscalerForSession(const char* a_reason)
{
	LatchRuntimeUpscalerFailure();
	if (runtimeUpscalerQuarantined)
		return;

	runtimeUpscalerQuarantined = true;
	runtimeUpgradeUnavailableReason = std::format("Runtime upscaler unavailable this session: {}. Using host FSR3 fallback.", a_reason ? a_reason : "unknown failure");
	logger::error("[FidelityFX] Quarantining runtime upscaler provider for this session: {}", a_reason ? a_reason : "unknown reason");
}

void FidelityFX::LatchRuntimeUpgradeFailure()
{
	if (runtimeUpgradeFailureLatched)
		return;

	if (runtimeUpgradeUnavailableReason.empty())
		runtimeUpgradeUnavailableReason = "Runtime upgrade dispatch failed this session; using FSR3 fallback.";
	logger::warn("[FidelityFX] {}", runtimeUpgradeUnavailableReason);
	runtimeUpgradeFailureLatched = true;
}

FidelityFX::RuntimeUpscalerFramePath FidelityFX::GetRuntimeUpscalerProviderFramePath(uint32_t a_requestedVersion) const
{
	return a_requestedVersion == kRuntimePreferredVersion ? RuntimeUpscalerFramePath::kRuntimeUpgrade : RuntimeUpscalerFramePath::kRuntimeFsr31;
}

bool FidelityFX::WasRuntimeUpscalerUsedThisFrame() const
{
	if (!runtimeUpscalerLastFramePathValid)
		return false;

	const uint32_t frame = globals::state ? globals::state->frameCount : 0;
	if (runtimeUpscalerLastFrameIndex != frame)
		return false;

	return runtimeUpscalerLastFramePath == RuntimeUpscalerFramePath::kRuntimeFsr31 ||
	       runtimeUpscalerLastFramePath == RuntimeUpscalerFramePath::kRuntimeUpgrade;
}

void FidelityFX::RecordRuntimeUpscalerFramePath(RuntimeUpscalerFramePath a_path)
{
	if (a_path == RuntimeUpscalerFramePath::kRuntimeFsr31 || a_path == RuntimeUpscalerFramePath::kRuntimeUpgrade)
		runtimeUpscalerLastFrameProviderName = GetRuntimeUpscalerProviderName();

	const uint32_t frame = globals::state ? globals::state->frameCount : 0;
	if (!runtimeUpscalerLastFramePathValid || runtimeUpscalerLastFrameIndex != frame) {
		runtimeUpscalerLastFramePathValid = true;
		runtimeUpscalerLastFrameIndex = frame;
		runtimeUpscalerLastFramePath = a_path;
		return;
	}

	if (static_cast<uint8_t>(a_path) > static_cast<uint8_t>(runtimeUpscalerLastFramePath))
		runtimeUpscalerLastFramePath = a_path;
}

bool FidelityFX::IsAmdAdapterDetected() const
{
	DXGI_ADAPTER_DESC adapterDesc{};
	if (TryGetCurrentAdapterDesc(adapterDesc))
		return adapterDesc.VendorId == kAmdVendorId;

	return false;
}

bool FidelityFX::IsNvidiaAdapterDetected() const
{
	DXGI_ADAPTER_DESC adapterDesc{};
	if (TryGetCurrentAdapterDesc(adapterDesc))
		return adapterDesc.VendorId == Streamline::kNvidiaVendorId;

	return false;
}

bool FidelityFX::IsRuntimeUpscalerPresent() const
{
	if (!featureRuntimeUpscaler || !runtimeUpscalerModule || !module)
		return false;
	if (!ffxModule.CreateContext || !ffxModule.DestroyContext || !ffxModule.Dispatch || !ffxModule.Query)
		return false;

	return true;
}

void FidelityFX::ProbeRuntimeUpscalerUpgrade(uint32_t a_displayWidth, uint32_t a_displayHeight)
{
	if (runtimeUpgradeProbeComplete || !a_displayWidth || !a_displayHeight)
		return;
	runtimeUpgradeProbeComplete = true;
	if (!IsRuntimeUpscalerPresent()) {
		runtimeUpgradeUnavailableReason = "Runtime upgrade requires the FidelityFX loader and upscaler DLLs to load successfully.";
		return;
	}

	auto& swapChain = globals::features::upscaling.dx12SwapChain;
	const bool createdByProbe = !swapChain.d3d12Device;
	QueryAndConfirmRuntimeUpgrade(a_displayWidth, a_displayHeight);
	if (RuntimeUpscalerPolicy::ReleaseProbeDevice(createdByProbe, runtimeUpscalerQuarantined, ShouldUseRuntimeUpscalerForFSR())) {
		ReleaseRuntimeUpscalerResourcesForRelatch();
		runtimeFence.Reset();
		runtimeNativeFence.Reset();
		swapChain.ReleaseD3D12Device();
	}
}

void FidelityFX::QueryAndConfirmRuntimeUpgrade(uint32_t a_displayWidth, uint32_t a_displayHeight)
{
	try {
		if (!EnsureRuntimeUpscalerInterop()) {
			runtimeUpgradeUnavailableReason = "Runtime upgrade requires working DX11/DX12 interoperability on the active device.";
			return;
		}
		if (!QueryRuntimeUpscalerUpgrade(globals::features::upscaling.dx12SwapChain.d3d12Device.get(), runtimeUpgradeUnavailableReason))
			return;
		runtimeUpgradeUnavailableReason = "The runtime reported an upgrade, but its context could not be initialized.";
		runtimeUpgradeAvailable = EnsureRuntimeUpscalerContexts(a_displayWidth, a_displayHeight, a_displayWidth, a_displayHeight,
			UseSplitPerEyeFSRContexts() ? 2u : 1u, kRuntimePreferredVersion);
		if (runtimeUpgradeAvailable) {
			runtimeUpgradeProviderName = GetRuntimeUpscalerProviderName();
			runtimeUpgradeUnavailableReason.clear();
		}
		DWORD faultCode = 0;
		if (!Util::SehGuarded([&] { DestroyRuntimeUpscalerContexts(false); }, &faultCode)) {
			runtimeUpgradeAvailable = false;
			QuarantineRuntimeUpscalerForSession("runtime upgrade probe context teardown faulted");
		}
	} catch (const std::exception& e) {
		runtimeUpgradeAvailable = false;
		QuarantineRuntimeUpscalerForSession(e.what());
	} catch (...) {
		runtimeUpgradeAvailable = false;
		QuarantineRuntimeUpscalerForSession("runtime upgrade capability probe threw");
	}
}

bool FidelityFX::IsRuntimeUpgradeAvailable() const
{
	return runtimeUpgradeAvailable;
}

bool FidelityFX::ShouldUseRuntimeUpscalerForFSR() const
{
	return RuntimeUpscalerPolicy::UseRuntimeProvider(IsRuntimeUpscalerPresent(), IsAmdAdapterDetected(), IsRuntimeUpgradeSelected());
}

bool FidelityFX::CanUseRuntimeUpscalerPath()
{
	if (runtimeUpscalerQuarantined || runtimeUpscalerFailureLatched)
		return false;
	return true;
}

bool FidelityFX::IsRuntimeUpgradeSelected() const
{
	return globals::features::upscaling.bootSnapshot.Boot(&Upscaling::Settings::fsr4RuntimeEnable) &&
	       IsRuntimeUpgradeAvailable();
}

bool FidelityFX::ShouldRequestRuntimeUpgrade() const
{
	return !runtimeUpgradeFailureLatched && IsRuntimeUpgradeSelected();
}

bool FidelityFX::EnsureRuntimeUpscalerInterop()
{
	auto& swapChain = globals::features::upscaling.dx12SwapChain;

	if (!globals::d3d::device || !globals::d3d::context)
		return false;

	try {
		if (!swapChain.d3d11Device)
			swapChain.SetD3D11Device(globals::d3d::device);
		if (!swapChain.d3d11Context)
			swapChain.SetD3D11DeviceContext(globals::d3d::context);

		if (!swapChain.d3d12Device) {
			winrt::com_ptr<IDXGIDevice> dxgiDevice;
			DX::ThrowIfFailed(globals::d3d::device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())));

			winrt::com_ptr<IDXGIAdapter> adapter;
			DX::ThrowIfFailed(dxgiDevice->GetAdapter(adapter.put()));
			swapChain.CreateD3D12Device(adapter.get());
		}

		if (!runtimeFence.fence12 || !runtimeFence.fence11) {
			runtimeFence.Create(swapChain.d3d12Device.get(), swapChain.d3d11Device.get(), "FidelityFX::RuntimeFence");
			for (auto& commandContext : runtimeCommandContexts)
				commandContext.fenceValue = 0;
			runtimeCommandContextCursor = 0;
		}

		if (!EnsureRuntimeCommandContexts())
			return false;
	} catch (const std::exception& e) {
		logger::error("[FidelityFX] Runtime upscaler interop setup failed: {}", e.what());
		return false;
	} catch (...) {
		logger::error("[FidelityFX] Runtime upscaler interop setup failed with an unknown exception");
		return false;
	}

	return swapChain.d3d11Device.get() &&
	       swapChain.d3d11Context.get() &&
	       swapChain.d3d12Device.get() &&
	       swapChain.commandQueue.get() &&
	       runtimeFence.fence11.get() &&
	       runtimeFence.fence12.get();
}

bool FidelityFX::EnsureRuntimeCommandContexts()
{
	auto& swapChain = globals::features::upscaling.dx12SwapChain;
	if (!swapChain.d3d12Device)
		return false;

	try {
		for (auto& commandContext : runtimeCommandContexts) {
			if (commandContext.commandAllocator && commandContext.commandList)
				continue;

			commandContext.commandList = nullptr;
			commandContext.commandAllocator = nullptr;
			commandContext.fenceValue = 0;

			DX::ThrowIfFailed(swapChain.d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandContext.commandAllocator)));
			DX::ThrowIfFailed(swapChain.d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commandContext.commandAllocator.get(), nullptr, IID_PPV_ARGS(&commandContext.commandList)));
			DX::ThrowIfFailed(commandContext.commandList->Close());
		}
	} catch (const std::exception& e) {
		logger::error("[FidelityFX] Runtime upscaler command context creation failed: {}", e.what());
		return false;
	} catch (...) {
		logger::error("[FidelityFX] Runtime upscaler command context creation failed with an unknown exception");
		return false;
	}

	return true;
}

FidelityFX::RuntimeCommandContext* FidelityFX::AcquireRuntimeCommandContext()
{
	if (!runtimeFence.fence12 || !EnsureRuntimeCommandContexts())
		return nullptr;

	const auto sharedCompleted = runtimeFence.fence12->GetCompletedValue();
	const auto nativeCompleted = runtimeNativeFence.fence12 ? runtimeNativeFence.fence12->GetCompletedValue() : UINT64_MAX;
	const uint32_t commandContextCount = static_cast<uint32_t>(runtimeCommandContexts.size());
	for (uint32_t i = 0; i < commandContextCount; ++i) {
		const uint32_t index = (runtimeCommandContextCursor + i) % commandContextCount;
		auto& commandContext = runtimeCommandContexts[index];
		if (!commandContext.commandAllocator || !commandContext.commandList)
			continue;
		if (commandContext.fenceValue != 0) {
			const auto completedValue = commandContext.nativeTimeline ? nativeCompleted : sharedCompleted;
			if (commandContext.fenceValue == UINT64_MAX || completedValue == UINT64_MAX || completedValue < commandContext.fenceValue)
				continue;
		}

		commandContext.fenceValue = 0;
		runtimeCommandContextCursor = (index + 1) % commandContextCount;
		return &commandContext;
	}

	uint32_t waitIndex = commandContextCount;
	uint64_t waitValue = std::numeric_limits<uint64_t>::max();
	for (uint32_t i = 0; i < commandContextCount; ++i) {
		auto& commandContext = runtimeCommandContexts[i];
		if (!commandContext.commandAllocator || !commandContext.commandList || commandContext.fenceValue == 0)
			continue;
		// Values from two independent timelines cannot be compared directly.
		if (commandContext.fenceValue != UINT64_MAX &&
			(waitIndex == commandContextCount ||
				(commandContext.nativeTimeline == runtimeCommandContexts[waitIndex].nativeTimeline && commandContext.fenceValue < waitValue))) {
			waitValue = commandContext.fenceValue;
			waitIndex = i;
		}
	}

	if (waitIndex == commandContextCount)
		return nullptr;

	auto& commandContext = runtimeCommandContexts[waitIndex];
	const auto& timeline = commandContext.nativeTimeline ? runtimeNativeFence : runtimeFence;
	if (!timeline.CpuWait(waitValue, SharedFence::kFenceTimeoutMs))
		return nullptr;
	commandContext.fenceValue = 0;
	runtimeCommandContextCursor = (waitIndex + 1) % commandContextCount;
	return &commandContext;
}

void FidelityFX::ResetRuntimeCommandContexts()
{
	for (auto& commandContext : runtimeCommandContexts) {
		commandContext.commandList = nullptr;
		commandContext.commandAllocator = nullptr;
		commandContext.compatibilityCpuUavs = nullptr;
		commandContext.compatibilityGpuUavs = nullptr;
		commandContext.manualExposure = nullptr;
		commandContext.exposureCpuUav = nullptr;
		commandContext.exposureGpuUav = nullptr;
		commandContext.fenceValue = 0;
	}
	runtimeCommandContextCursor = 0;
}

bool FidelityFX::WaitForRuntimeD3D12Fence(uint64_t a_value)
{
	return runtimeFence.CpuWait(a_value, SharedFence::kFenceTimeoutMs);
}

void FidelityFX::WaitForRuntimeUpscalerIdle()
{
	auto& swapChain = globals::features::upscaling.dx12SwapChain;
	if (!runtimeFence.fence12 && !runtimeFence.fence11)
		return;

	try {
		if (swapChain.d3d11Context && runtimeFence.fence11 && runtimeFence.fence12) {
			const uint64_t d3d11FenceValue = runtimeFence.Next();
			DX::ThrowIfFailed(swapChain.d3d11Context->Signal(runtimeFence.fence11.get(), d3d11FenceValue));
			swapChain.d3d11Context->Flush();
			(void)WaitForRuntimeD3D12Fence(d3d11FenceValue);
		} else if (globals::d3d::context) {
			globals::d3d::context->Flush();
		}

		if (swapChain.commandQueue && runtimeFence.fence12) {
			const uint64_t d3d12FenceValue = runtimeFence.Next();
			DX::ThrowIfFailed(swapChain.commandQueue->Signal(runtimeFence.fence12.get(), d3d12FenceValue));
			(void)WaitForRuntimeD3D12Fence(d3d12FenceValue);
		}

		if (runtimeFence.fence12) {
			for (auto& commandContext : runtimeCommandContexts) {
				const auto& timeline = commandContext.nativeTimeline ? runtimeNativeFence : runtimeFence;
				if (!timeline.fence12 || commandContext.fenceValue == 0 || commandContext.fenceValue == UINT64_MAX)
					continue;
				const auto completedValue = timeline.fence12->GetCompletedValue();
				if (completedValue != UINT64_MAX && completedValue >= commandContext.fenceValue)
					commandContext.fenceValue = 0;
			}
		}
	} catch (const std::exception& e) {
		logger::debug("[FidelityFX] Runtime upscaler idle wait failed: {}", e.what());
	} catch (...) {
		logger::debug("[FidelityFX] Runtime upscaler idle wait failed with an unknown exception");
	}
}

void FidelityFX::DestroyRuntimeUpscalerContexts(bool a_waitForIdle)
{
	if (a_waitForIdle)
		WaitForRuntimeUpscalerIdle();

	for (uint32_t i = 0; i < std::size(runtimeUpscalerContexts); ++i) {
		if (runtimeUpscalerContexts[i])
			(void)ffx::DestroyContext(runtimeUpscalerContexts[i]);
		runtimeUpscalerContexts[i] = nullptr;
	}

	runtimeUpscalerContextCount = 0;
	runtimeUpscalerMaxRenderWidth = 0;
	runtimeUpscalerMaxRenderHeight = 0;
	runtimeUpscalerMaxDisplayWidth = 0;
	runtimeUpscalerMaxDisplayHeight = 0;
	runtimeUpscalerRequestedVersion = 0;
	runtimeLastNativeDispatch = runtimeLastCompatibilityDispatch = false;
	runtimeLastNativeIdentity = {};
}

void FidelityFX::DestroyRuntimeUpscalerResources(bool a_waitForIdle)
{
	if (a_waitForIdle)
		WaitForRuntimeUpscalerIdle();

	DeleteWrappedResourceArray(runtimeColorShared);
	DeleteWrappedResourceArray(runtimeDepthShared);
	DeleteWrappedResourceArray(runtimeMotionShared);
	DeleteWrappedResourceArray(runtimeReactiveShared);
	DeleteWrappedResourceArray(runtimeTransparencyShared);
	DeleteWrappedResourceArray(runtimeOutputShared);
	for (auto& output : runtimeOutputNative)
		output = nullptr;

	runtimeColorSharedDesc = {};
	runtimeDepthSharedDesc = {};
	runtimeMotionSharedDesc = {};
	runtimeReactiveSharedDesc = {};
	runtimeTransparencySharedDesc = {};
	runtimeOutputSharedDesc = {};
	runtimeNativeOnlyResources = false;
	runtimeDirectOutputResources = false;
}

bool FidelityFX::HasRuntimeUpscalerResources() const
{
	bool hasRuntimeResources =
		runtimeUpscalerContextCount != 0 ||
		pendingRuntimeTeardownD3D11FenceValue != 0 ||
		pendingRuntimeTeardownD3D12FenceValue != 0;
	for (auto* resource : runtimeColorShared)
		hasRuntimeResources = hasRuntimeResources || resource != nullptr;
	for (auto* resource : runtimeDepthShared)
		hasRuntimeResources = hasRuntimeResources || resource != nullptr;
	for (auto* resource : runtimeMotionShared)
		hasRuntimeResources = hasRuntimeResources || resource != nullptr;
	for (auto* resource : runtimeReactiveShared)
		hasRuntimeResources = hasRuntimeResources || resource != nullptr;
	for (auto* resource : runtimeTransparencyShared)
		hasRuntimeResources = hasRuntimeResources || resource != nullptr;
	for (auto* resource : runtimeOutputShared)
		hasRuntimeResources = hasRuntimeResources || resource != nullptr;
	for (const auto& resource : runtimeOutputNative)
		hasRuntimeResources = hasRuntimeResources || bool(resource);
	return hasRuntimeResources;
}

bool FidelityFX::PollRuntimeUpscalerTeardownIdle()
{
	auto& swapChain = globals::features::upscaling.dx12SwapChain;
	if (!runtimeFence.fence12 && !runtimeFence.fence11) {
		pendingRuntimeTeardownD3D11FenceValue = 0;
		pendingRuntimeTeardownD3D12FenceValue = 0;
		return true;
	}

	try {
		if (pendingRuntimeTeardownD3D11FenceValue != 0 &&
			(!swapChain.d3d11Context || !runtimeFence.fence11 || !runtimeFence.fence12)) {
			pendingRuntimeTeardownD3D11FenceValue = 0;
		}
		if (pendingRuntimeTeardownD3D12FenceValue != 0 && (!swapChain.commandQueue || !runtimeFence.fence12)) {
			pendingRuntimeTeardownD3D12FenceValue = 0;
		}

		// Once the DX12 drain is submitted, poll that exact value. A new DX11
		// signal on the shared fence could otherwise overtake the pending queue drain.
		if (pendingRuntimeTeardownD3D12FenceValue == 0) {
			if (swapChain.d3d11Context && runtimeFence.fence11 && runtimeFence.fence12) {
				if (pendingRuntimeTeardownD3D11FenceValue == 0) {
					pendingRuntimeTeardownD3D11FenceValue = runtimeFence.Next();
					DX::ThrowIfFailed(swapChain.d3d11Context->Signal(runtimeFence.fence11.get(), pendingRuntimeTeardownD3D11FenceValue));
					swapChain.d3d11Context->Flush();
				}

				if (runtimeFence.fence12->GetCompletedValue() < pendingRuntimeTeardownD3D11FenceValue)
					return false;

				pendingRuntimeTeardownD3D11FenceValue = 0;
			} else if (globals::d3d::context) {
				globals::d3d::context->Flush();
			}
		}

		if (swapChain.commandQueue && runtimeFence.fence12) {
			if (pendingRuntimeTeardownD3D12FenceValue == 0) {
				pendingRuntimeTeardownD3D12FenceValue = runtimeFence.Next();
				DX::ThrowIfFailed(swapChain.commandQueue->Signal(runtimeFence.fence12.get(), pendingRuntimeTeardownD3D12FenceValue));
			}

			if (runtimeFence.fence12->GetCompletedValue() < pendingRuntimeTeardownD3D12FenceValue)
				return false;

			pendingRuntimeTeardownD3D12FenceValue = 0;
		}
	} catch (const std::exception& e) {
		static bool loggedTeardownPollFailure = false;
		if (!loggedTeardownPollFailure) {
			logger::debug("[FidelityFX] Runtime upscaler teardown poll failed: {}", e.what());
			loggedTeardownPollFailure = true;
		}
		pendingRuntimeTeardownD3D11FenceValue = 0;
		pendingRuntimeTeardownD3D12FenceValue = 0;
		return true;
	} catch (...) {
		pendingRuntimeTeardownD3D11FenceValue = 0;
		pendingRuntimeTeardownD3D12FenceValue = 0;
		return true;
	}

	return true;
}

bool FidelityFX::PollRuntimeUpscalerTeardownReady()
{
	if (!HasRuntimeUpscalerResources()) {
		pendingRuntimeTeardownD3D11FenceValue = 0;
		pendingRuntimeTeardownD3D12FenceValue = 0;
		return true;
	}

	return PollRuntimeUpscalerTeardownIdle();
}

void FidelityFX::ResetRuntimeUpscalerResources(bool a_invalidateProviderCache)
{
	WaitForRuntimeUpscalerIdle();
	DestroyRuntimeUpscalerContexts(false);
	DestroyRuntimeUpscalerResources(false);
	ResetRuntimeUpscalerTracking(a_invalidateProviderCache);
}

void FidelityFX::ReleaseRuntimeUpscalerResourcesForRelatch(bool a_waitForIdle)
{
	if (a_waitForIdle)
		WaitForRuntimeUpscalerIdle();

	DestroyRuntimeUpscalerContexts(false);
	DestroyRuntimeUpscalerResources(false);
	ResetRuntimeCommandContexts();
	pendingRuntimeTeardownD3D11FenceValue = 0;
	pendingRuntimeTeardownD3D12FenceValue = 0;
}

bool FidelityFX::EnsureRuntimeUpscalerContexts(uint32_t a_fullRenderWidth, uint32_t a_fullRenderHeight, uint32_t a_fullDisplayWidth, uint32_t a_fullDisplayHeight, uint32_t a_contextCount, uint32_t a_requestedVersion)
{
	if (!a_fullRenderWidth || !a_fullRenderHeight || !a_fullDisplayWidth || !a_fullDisplayHeight) {
		return false;
	}
	if (a_contextCount == 0 || a_contextCount > std::size(runtimeUpscalerContexts)) {
		return false;
	}
	if (!EnsureRuntimeUpscalerInterop()) {
		return false;
	}
	if (!ffxModule.CreateContext || !ffxModule.DestroyContext || !ffxModule.Query) {
		return false;
	}

	bool allContextsValid = true;
	for (uint32_t i = 0; i < a_contextCount; ++i) {
		if (!runtimeUpscalerContexts[i]) {
			allContextsValid = false;
			break;
		}
	}

	const bool fullNative = globals::features::dx12Control.GetActiveMode() == DX12Native::RendererMode::FullNative;
	const bool ncExposure = fullNative && !globals::features::upscaling.IsNativeCompatibilityView() &&
		globals::features::dx12NativeScene().EyeAdaptationEnabled();
	const bool autoExposure = !fullNative || (!ncExposure && globals::features::upscaling.settings.nativeFsrAutoExposure);
	const bool needsRecreate =
		!allContextsValid ||
		runtimeUpscalerContextCount != a_contextCount ||
		runtimeUpscalerMaxRenderWidth != a_fullRenderWidth ||
		runtimeUpscalerMaxRenderHeight != a_fullRenderHeight ||
		runtimeUpscalerMaxDisplayWidth != a_fullDisplayWidth ||
		runtimeUpscalerMaxDisplayHeight != a_fullDisplayHeight ||
		runtimeUpscalerRequestedVersion != a_requestedVersion || runtimeUpscalerAutoExposure != autoExposure;

	if (!needsRecreate && runtimeUpscalerContextCount == a_contextCount)
		return true;

	DestroyRuntimeUpscalerContexts();

	auto& swapChain = globals::features::upscaling.dx12SwapChain;

	ffx::CreateBackendDX12Desc backendDesc{};
	backendDesc.device = swapChain.d3d12Device.get();

	for (uint32_t i = 0; i < a_contextCount; ++i) {
		ffx::CreateContextDescUpscale createDesc{};
		createDesc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
		if (autoExposure)
			createDesc.flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
		if (globals::features::reverseZ.IsActive())
			createDesc.flags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
		createDesc.maxRenderSize = { a_fullRenderWidth, a_fullRenderHeight };
		createDesc.maxUpscaleSize = { a_fullDisplayWidth, a_fullDisplayHeight };

		const auto result = CreateRuntimeUpscalerContext(runtimeUpscalerContexts[i], createDesc, backendDesc, a_requestedVersion);
		if (result != FFX_API_RETURN_OK) {
			runtimeUpgradeUnavailableReason = std::format("Runtime upscaler context creation failed (code {}).", static_cast<uint32_t>(result));
			logger::error("[FidelityFX] {}", runtimeUpgradeUnavailableReason);
			DestroyRuntimeUpscalerContexts();
			return false;
		}
	}

	runtimeUpscalerContextCount = a_contextCount;
	runtimeUpscalerMaxRenderWidth = a_fullRenderWidth;
	runtimeUpscalerMaxRenderHeight = a_fullRenderHeight;
	runtimeUpscalerMaxDisplayWidth = a_fullDisplayWidth;
	runtimeUpscalerMaxDisplayHeight = a_fullDisplayHeight;
	runtimeUpscalerRequestedVersion = a_requestedVersion;
	runtimeUpscalerAutoExposure = autoExposure;

	uint64_t selectedProviderVersionId = 0;
	std::string selectedProviderVersionName;
	for (uint32_t i = 0; i < a_contextCount; ++i) {
		ffxQueryGetProviderVersion providerQuery{};
		providerQuery.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
		providerQuery.header.pNext = nullptr;
		providerQuery.versionId = 0;
		providerQuery.versionName = nullptr;

		const auto queryResult = QueryRuntimeProvider(&runtimeUpscalerContexts[i], &providerQuery.header);
		const std::string providerVersionName = providerQuery.versionName ? providerQuery.versionName : "";
		const bool providerIdentityKnown = queryResult == FFX_API_RETURN_OK &&
		                                   (providerQuery.versionId != 0 || !providerVersionName.empty());
		const bool providerIsUpgrade = RuntimeProviderVersion(providerVersionName) > Fsr3Version;
		const bool providerMatchesSelection = providerIsUpgrade == (a_requestedVersion == kRuntimePreferredVersion);
		const bool providerMatchesOtherContexts = i == 0 ||
		                                          (providerQuery.versionId == selectedProviderVersionId && providerVersionName == selectedProviderVersionName);
		if (!providerIdentityKnown || !providerMatchesSelection || !providerMatchesOtherContexts) {
			auto providerName = RuntimeProviderDisplayName(providerQuery.versionId, providerVersionName);
			if (providerName.empty())
				providerName = "unknown";

			const char* failureReason = "differs from the other runtime contexts";
			if (!providerIdentityKnown)
				failureReason = "identity is unknown";
			else if (!providerMatchesSelection)
				failureReason = a_requestedVersion == kRuntimePreferredVersion ? "does not report a newer version than the host FSR3 SDK" : "is an upgrade, but the FSR3 fallback was selected";
			logger::error("[FidelityFX] Runtime upscaler context {} provider '{}' {} for FSR version {} (query code {}, Render: {}x{}, Display: {}x{}).",
				i,
				providerName,
				failureReason,
				a_requestedVersion == kRuntimePreferredVersion ? "Runtime preferred" : UpscalerVersionToString(a_requestedVersion),
				static_cast<uint32_t>(queryResult),
				a_fullRenderWidth,
				a_fullRenderHeight,
				a_fullDisplayWidth,
				a_fullDisplayHeight);
			runtimeUpgradeUnavailableReason = std::format("Runtime provider {}: {}.", providerName, failureReason);
			DestroyRuntimeUpscalerContexts();
			return false;
		}

		if (i == 0) {
			selectedProviderVersionId = providerQuery.versionId;
			selectedProviderVersionName = providerVersionName;
		}
	}

	runtimeUpscalerProviderMatchedVersionId = selectedProviderVersionId;
	runtimeUpscalerProviderMatchedVersionName = RuntimeProviderDisplayName(selectedProviderVersionId, selectedProviderVersionName);
	if (a_requestedVersion == kRuntimePreferredVersion)
		runtimeUpgradeProviderName = runtimeUpscalerProviderMatchedVersionName;

	return true;
}

bool FidelityFX::EnsureRuntimeUpscalerSharedResources(uint32_t a_contextCount, uint32_t a_fullRenderWidth, uint32_t a_fullRenderHeight, uint32_t a_fullDisplayWidth, uint32_t a_fullDisplayHeight,
	const D3D11_TEXTURE2D_DESC& a_colorDesc,
	const D3D11_TEXTURE2D_DESC& a_depthDesc,
	const D3D11_TEXTURE2D_DESC& a_motionDesc,
	const D3D11_TEXTURE2D_DESC& a_reactiveDesc,
	const D3D11_TEXTURE2D_DESC& a_transparencyDesc,
	const D3D11_TEXTURE2D_DESC& a_outputDesc, bool a_nativeOnly, bool a_compatibility, bool a_directOutput)
{
	if (!EnsureRuntimeUpscalerInterop())
		return false;
	if (a_contextCount == 0 || a_contextCount > std::size(runtimeColorShared))
		return false;

	const D3D11_TEXTURE2D_DESC desiredColorDesc = MakeSharedTextureDesc(a_colorDesc, a_fullRenderWidth, a_fullRenderHeight, 0);
	const UINT guideBindFlags = a_compatibility ? UINT(D3D11_BIND_UNORDERED_ACCESS) : 0u;
	const D3D11_TEXTURE2D_DESC desiredDepthDesc = MakeSharedTextureDesc(a_depthDesc, a_fullRenderWidth, a_fullRenderHeight, guideBindFlags);
	const D3D11_TEXTURE2D_DESC desiredMotionDesc = MakeSharedTextureDesc(a_motionDesc, a_fullRenderWidth, a_fullRenderHeight, guideBindFlags);
	const D3D11_TEXTURE2D_DESC desiredReactiveDesc = MakeSharedTextureDesc(a_reactiveDesc, a_fullRenderWidth, a_fullRenderHeight, guideBindFlags);
	const D3D11_TEXTURE2D_DESC desiredTransparencyDesc = MakeSharedTextureDesc(a_transparencyDesc, a_fullRenderWidth, a_fullRenderHeight, guideBindFlags);
	const UINT outputBindFlags = D3D11_BIND_UNORDERED_ACCESS | (a_nativeOnly ? UINT(D3D11_BIND_SHADER_RESOURCE) : 0u);
	const D3D11_TEXTURE2D_DESC desiredOutputDesc = MakeSharedTextureDesc(a_outputDesc, a_fullDisplayWidth, a_fullDisplayHeight, outputBindFlags);

	const auto valid = [](const WrappedResource* resource) {
		return resource && resource->resource11 && resource->resource;
	};
	bool missingRequiredResource = false;
	for (uint32_t i = 0; i < a_contextCount; ++i) {
		if ((a_directOutput ? !runtimeOutputNative[i] : !valid(runtimeOutputShared[i])) || (!a_nativeOnly &&
			(!valid(runtimeColorShared[i]) || !valid(runtimeDepthShared[i]) || !valid(runtimeMotionShared[i]) ||
				!valid(runtimeReactiveShared[i]) || !valid(runtimeTransparencyShared[i])))) {
			missingRequiredResource = true;
			break;
		}
	}

	const bool needsRecreate =
		missingRequiredResource || runtimeNativeOnlyResources != a_nativeOnly || runtimeDirectOutputResources != a_directOutput ||
		(!a_nativeOnly && (!SameTextureDesc(runtimeColorSharedDesc, desiredColorDesc) ||
			!SameTextureDesc(runtimeDepthSharedDesc, desiredDepthDesc) ||
			!SameTextureDesc(runtimeMotionSharedDesc, desiredMotionDesc) ||
			!SameTextureDesc(runtimeReactiveSharedDesc, desiredReactiveDesc) ||
			!SameTextureDesc(runtimeTransparencySharedDesc, desiredTransparencyDesc))) ||
		!SameTextureDesc(runtimeOutputSharedDesc, desiredOutputDesc);

	if (!needsRecreate) {
		for (uint32_t i = a_contextCount; i < std::size(runtimeColorShared); ++i) {
			delete runtimeColorShared[i];
			runtimeColorShared[i] = nullptr;
			delete runtimeDepthShared[i];
			runtimeDepthShared[i] = nullptr;
			delete runtimeMotionShared[i];
			runtimeMotionShared[i] = nullptr;
			delete runtimeReactiveShared[i];
			runtimeReactiveShared[i] = nullptr;
			delete runtimeTransparencyShared[i];
			runtimeTransparencyShared[i] = nullptr;
			delete runtimeOutputShared[i];
			runtimeOutputShared[i] = nullptr;
			runtimeOutputNative[i] = nullptr;
		}
		return true;
	}

	DestroyRuntimeUpscalerResources();

	auto& swapChain = globals::features::upscaling.dx12SwapChain;

	try {
		for (uint32_t i = 0; i < a_contextCount; ++i) {
			if (!a_nativeOnly) {
				runtimeColorShared[i] = new WrappedResource(desiredColorDesc, swapChain.d3d11Device.get(), swapChain.d3d12Device.get(), std::format("RuntimeUpscaler::ColorShared{}", i));
				runtimeDepthShared[i] = new WrappedResource(desiredDepthDesc, swapChain.d3d11Device.get(), swapChain.d3d12Device.get(), std::format("RuntimeUpscaler::DepthShared{}", i));
				runtimeMotionShared[i] = new WrappedResource(desiredMotionDesc, swapChain.d3d11Device.get(), swapChain.d3d12Device.get(), std::format("RuntimeUpscaler::MotionShared{}", i));
				runtimeReactiveShared[i] = new WrappedResource(desiredReactiveDesc, swapChain.d3d11Device.get(), swapChain.d3d12Device.get(), std::format("RuntimeUpscaler::ReactiveShared{}", i));
				runtimeTransparencyShared[i] = new WrappedResource(desiredTransparencyDesc, swapChain.d3d11Device.get(), swapChain.d3d12Device.get(), std::format("RuntimeUpscaler::TransparencyShared{}", i));
			}
			if (a_directOutput) {
				const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
				const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(desiredOutputDesc.Format, desiredOutputDesc.Width, desiredOutputDesc.Height,
					1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				DX::ThrowIfFailed(swapChain.d3d12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(runtimeOutputNative[i].put())));
				runtimeOutputNative[i]->SetName(L"RuntimeUpscaler::NativeOutput");
			} else {
				runtimeOutputShared[i] = new WrappedResource(desiredOutputDesc, swapChain.d3d11Device.get(), swapChain.d3d12Device.get(), std::format("RuntimeUpscaler::OutputShared{}", i));
			}
		}
	} catch (const std::exception& e) {
		logger::error("[FidelityFX] Runtime upscaler shared resource creation failed: {}", e.what());
		DestroyRuntimeUpscalerResources();
		return false;
	} catch (...) {
		logger::error("[FidelityFX] Runtime upscaler shared resource creation failed with an unknown exception");
		DestroyRuntimeUpscalerResources();
		return false;
	}

	runtimeColorSharedDesc = desiredColorDesc;
	runtimeDepthSharedDesc = desiredDepthDesc;
	runtimeMotionSharedDesc = desiredMotionDesc;
	runtimeReactiveSharedDesc = desiredReactiveDesc;
	runtimeTransparencySharedDesc = desiredTransparencyDesc;
	runtimeOutputSharedDesc = desiredOutputDesc;
	runtimeNativeOnlyResources = a_nativeOnly;
	runtimeDirectOutputResources = a_directOutput;

	return true;
}

bool FidelityFX::DispatchRuntimeUpscalerSingle(uint32_t a_contextIndex, ID3D11Resource* a_color, ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
	ID3D11Resource* a_reactiveMask, ID3D11Resource* a_transparencyCompositionMask, ID3D11Resource* a_output,
	uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_displayWidth, uint32_t a_displayHeight,
	float a_motionVectorScaleX, float a_motionVectorScaleY, float a_sharpness,
	const NativeComposite::Output* a_native, bool a_compatibility)
{
	const auto* native = a_native && a_native->upscale ? &*a_native->upscale : nullptr;
	if (a_native && !native)
		return false;
	if (a_contextIndex >= runtimeUpscalerContextCount || !runtimeUpscalerContexts[a_contextIndex])
		return false;
	if (!a_output || (!native && !a_color) ||
		(!native && !a_compatibility && (!a_depth || !a_motionVectors || !a_reactiveMask || !a_transparencyCompositionMask)))
		return false;
	if (!a_renderWidth || !a_renderHeight || !a_displayWidth || !a_displayHeight)
		return false;

	D3D11_TEXTURE2D_DESC colorDesc{};
	D3D11_TEXTURE2D_DESC depthDesc{};
	D3D11_TEXTURE2D_DESC motionDesc{};
	D3D11_TEXTURE2D_DESC reactiveDesc{};
	D3D11_TEXTURE2D_DESC transparencyDesc{};
	D3D11_TEXTURE2D_DESC outputDesc{};
	if (!TryGetTexture2DDesc(a_output, outputDesc))
		return false;
	if (!native) {
		if (!TryGetTexture2DDesc(a_color, colorDesc))
			return false;
		if (a_compatibility) {
			if (a_renderWidth > colorDesc.Width || a_renderHeight > colorDesc.Height)
				return false;
			depthDesc = motionDesc = reactiveDesc = transparencyDesc = colorDesc;
			depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
			motionDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
			reactiveDesc.Format = transparencyDesc.Format = DXGI_FORMAT_R8_UNORM;
		} else if (!TryGetTexture2DDesc(a_depth, depthDesc) ||
			!TryGetTexture2DDesc(a_motionVectors, motionDesc) ||
			!TryGetTexture2DDesc(a_reactiveMask, reactiveDesc) ||
			!TryGetTexture2DDesc(a_transparencyCompositionMask, transparencyDesc)) {
			return false;
		}
	}

	const bool directOutput = native && globals::features::upscaling.dx12SwapChain.IsNativeSceneFramePending(a_native->identity.frame);
	if (!EnsureRuntimeUpscalerSharedResources(
			runtimeUpscalerContextCount,
			runtimeUpscalerMaxRenderWidth,
			runtimeUpscalerMaxRenderHeight,
			runtimeUpscalerMaxDisplayWidth,
			runtimeUpscalerMaxDisplayHeight,
			colorDesc,
			depthDesc,
			motionDesc,
			reactiveDesc,
			transparencyDesc,
			outputDesc, native != nullptr, a_compatibility, directOutput)) {
		return false;
	}

	auto& swapChain = globals::features::upscaling.dx12SwapChain;
	auto& upscaling = globals::features::upscaling;
	auto state = globals::state;

	if (!swapChain.d3d11Context || !swapChain.commandQueue || !runtimeFence.fence11 || !runtimeFence.fence12)
		return false;
	if (!state)
		return false;

	const auto validShared = [](const WrappedResource* resource) {
		return resource && resource->resource11 && resource->resource;
	};
	if (directOutput ? !runtimeOutputNative[a_contextIndex] : !validShared(runtimeOutputShared[a_contextIndex]))
		return false;
	auto* outputResource = directOutput ? runtimeOutputNative[a_contextIndex].get() : runtimeOutputShared[a_contextIndex]->resource.get();
	std::array<ID3D12Resource*, NativeComposite::kUpscaleInputCount> inputs{};
	if (native) {
		if (a_native->extent != NativeComposite::Extent{ a_renderWidth, a_renderHeight } ||
			!native->ready || !a_native->fenceValue || a_native->fenceValue == UINT64_MAX ||
			native->ready->GetCompletedValue() == UINT64_MAX)
			return false;
		for (size_t i = 0; i < inputs.size(); ++i) {
			inputs[i] = native->resources[i].get();
			winrt::com_ptr<ID3D12Device> owner;
			if (!inputs[i] || FAILED(inputs[i]->GetDevice(IID_PPV_ARGS(owner.put()))) || owner.get() != swapChain.d3d12Device.get())
				return false;
		}
	} else {
		const std::array shared{ runtimeColorShared[a_contextIndex], runtimeDepthShared[a_contextIndex],
			runtimeMotionShared[a_contextIndex], runtimeReactiveShared[a_contextIndex], runtimeTransparencyShared[a_contextIndex] };
		for (size_t i = 0; i < shared.size(); ++i) {
			if (!validShared(shared[i]))
				return false;
			inputs[i] = shared[i]->resource.get();
		}
	}

	if (directOutput && !runtimeNativeFence.fence12) {
		const auto hr = swapChain.d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(runtimeNativeFence.fence12.put()));
		if (FAILED(hr)) {
			logger::error("[FidelityFX] Native dispatch fence creation failed: 0x{:08X}", static_cast<uint32_t>(hr));
			return false;
		}
		runtimeNativeFence.fence12->SetName(L"FidelityFX::NativeDispatchFence");
	}
	auto& submitFence = directOutput ? runtimeNativeFence : runtimeFence;
	auto* commandContext = AcquireRuntimeCommandContext();
	if (!commandContext)
		return false;
	commandContext->nativeTimeline = directOutput;

	auto* commandAllocator = commandContext->commandAllocator.get();
	auto* commandList = commandContext->commandList.get();
	if (!commandAllocator || !commandList)
		return false;

	CS_GPU_PASS_INDEXED(globals::game::isVR ? 1 + a_contextIndex : 0,
		"Upscaling::RuntimeUpscalerDispatch", "Upscaling::RuntimeUpscalerDispatch Eye 0", "Upscaling::RuntimeUpscalerDispatch Eye 1");

	bool dispatchOk = false;
	bool commandListSubmitted = false;
	bool commandFenceTracked = false;
	try {
		auto copyIntoShared = [&](ID3D11Resource* a_source, WrappedResource* a_destination, uint32_t a_width, uint32_t a_height, uint32_t a_maxWidth, uint32_t a_maxHeight) {
			if (!a_source || !a_destination || !a_destination->resource11)
				return false;

			const uint32_t copyWidth = std::min(a_width, a_maxWidth);
			const uint32_t copyHeight = std::min(a_height, a_maxHeight);
			if (!copyWidth || !copyHeight)
				return false;

			D3D11_BOX sourceBox{};
			sourceBox.left = 0;
			sourceBox.top = 0;
			sourceBox.front = 0;
			sourceBox.right = copyWidth;
			sourceBox.bottom = copyHeight;
			sourceBox.back = 1;
			swapChain.d3d11Context->CopySubresourceRegion(a_destination->resource11, 0, 0, 0, 0, a_source, 0, &sourceBox);
			return true;
		};

		if (!native && (!copyIntoShared(a_color, runtimeColorShared[a_contextIndex],
			a_compatibility ? a_renderWidth : colorDesc.Width, a_compatibility ? a_renderHeight : colorDesc.Height,
			runtimeColorSharedDesc.Width, runtimeColorSharedDesc.Height) ||
			(!a_compatibility && (!copyIntoShared(a_depth, runtimeDepthShared[a_contextIndex], depthDesc.Width, depthDesc.Height, runtimeDepthSharedDesc.Width, runtimeDepthSharedDesc.Height) ||
			!copyIntoShared(a_motionVectors, runtimeMotionShared[a_contextIndex], motionDesc.Width, motionDesc.Height, runtimeMotionSharedDesc.Width, runtimeMotionSharedDesc.Height) ||
			!copyIntoShared(a_reactiveMask, runtimeReactiveShared[a_contextIndex], reactiveDesc.Width, reactiveDesc.Height, runtimeReactiveSharedDesc.Width, runtimeReactiveSharedDesc.Height) ||
			!copyIntoShared(a_transparencyCompositionMask, runtimeTransparencyShared[a_contextIndex], transparencyDesc.Width, transparencyDesc.Height, runtimeTransparencySharedDesc.Width, runtimeTransparencySharedDesc.Height))))) {
			logger::error("[FidelityFX] Runtime upscaler shared-resource copy failed for eye {}", a_contextIndex);
			dispatchOk = false;
		} else {
			// Shared inputs and output require DX11 ordering. The direct native route
			// has neither: NC owns the inputs and the presentation queue owns output.
			// Resource-route changes drain the old allocations before replacing them.
			if (!directOutput) {
				const uint64_t d3d11SubmitFence = runtimeFence.Next();
				DX::ThrowIfFailed(swapChain.d3d11Context->Signal(runtimeFence.fence11.get(), d3d11SubmitFence));
				DX::ThrowIfFailed(swapChain.commandQueue->Wait(runtimeFence.fence12.get(), d3d11SubmitFence));
			}
			if (native)
				DX::ThrowIfFailed(swapChain.commandQueue->Wait(native->ready.get(), a_native->fenceValue));

			DX::ThrowIfFailed(commandAllocator->Reset());
			DX::ThrowIfFailed(commandList->Reset(commandAllocator, nullptr));

			if (a_compatibility) {
				// No DXR, no depth conversion or mask encoding on DX11: menu
				// color is the engine compatibility image, history is always reset.
				auto* device = swapChain.d3d12Device.get();
				if (!commandContext->compatibilityCpuUavs || !commandContext->compatibilityGpuUavs) {
					D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
					DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(commandContext->compatibilityCpuUavs.put())));
					heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
					DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(commandContext->compatibilityGpuUavs.put())));
				}
				ID3D12DescriptorHeap* heaps[]{ commandContext->compatibilityGpuUavs.get() };
				commandList->SetDescriptorHeaps(1, heaps);
				auto cpu = commandContext->compatibilityCpuUavs->GetCPUDescriptorHandleForHeapStart();
				auto gpu = commandContext->compatibilityGpuUavs->GetGPUDescriptorHandleForHeapStart();
				const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				for (size_t i = 1; i < inputs.size(); ++i) {
					auto* resource = inputs[i];
					D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
					view.Format = resource->GetDesc().Format;
					view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
					device->CreateUnorderedAccessView(resource, nullptr, &view, cpu);
					device->CopyDescriptorsSimple(1, { commandContext->compatibilityGpuUavs->GetCPUDescriptorHandleForHeapStart().ptr + (i - 1) * step }, cpu,
						D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
					const auto begin = CD3DX12_RESOURCE_BARRIER::Transition(resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					commandList->ResourceBarrier(1, &begin);
					const float value = i == 1 ? (globals::features::reverseZ.IsActive() ? 0.0f : 1.0f) : (i == 3 ? 1.0f : 0.0f);
					const float clear[]{ value, value, value, value };
					commandList->ClearUnorderedAccessViewFloat(gpu, cpu, resource, clear, 0, nullptr);
					const auto end = CD3DX12_RESOURCE_BARRIER::Transition(resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
					commandList->ResourceBarrier(1, &end);
					cpu.ptr += step;
					gpu.ptr += step;
				}
			}
			std::array<D3D12_RESOURCE_BARRIER, NativeComposite::kUpscaleInputCount + 1> beginBarriers{};
			for (size_t i = 0; i < inputs.size(); ++i)
				beginBarriers[i] = CD3DX12_RESOURCE_BARRIER::Transition(inputs[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			beginBarriers.back() = CD3DX12_RESOURCE_BARRIER::Transition(outputResource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			commandList->ResourceBarrier(static_cast<UINT>(beginBarriers.size()), beginBarriers.data());

			// The runtime requires a real exposure resource when auto exposure is disabled.
			// Each in-flight command context owns its texture and descriptors until its fence retires.
			if (!runtimeUpscalerAutoExposure) {
				auto* device = swapChain.d3d12Device.get();
				if (!commandContext->manualExposure || !commandContext->exposureCpuUav || !commandContext->exposureGpuUav) {
					const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
					commandContext->manualExposure = nullptr;
					commandContext->exposureCpuUav = nullptr;
					commandContext->exposureGpuUav = nullptr;
					DX::ThrowIfFailed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(commandContext->manualExposure.put())));
					D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
					DX::ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(commandContext->exposureCpuUav.put())));
					heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
					DX::ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(commandContext->exposureGpuUav.put())));
					D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
					view.Format = DXGI_FORMAT_R32_FLOAT;
					view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
					const auto cpu = commandContext->exposureCpuUav->GetCPUDescriptorHandleForHeapStart();
					device->CreateUnorderedAccessView(commandContext->manualExposure.get(), nullptr, &view, cpu);
					device->CopyDescriptorsSimple(1, commandContext->exposureGpuUav->GetCPUDescriptorHandleForHeapStart(), cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				}
				ID3D12DescriptorHeap* heaps[]{ commandContext->exposureGpuUav.get() };
				commandList->SetDescriptorHeaps(1, heaps);
				const float configured = native && native->eyeAdapted ? 1.f : upscaling.settings.nativeFsrExposure;
				const float exposure = std::isfinite(configured) ? std::clamp(configured, 0.125f, 8.0f) : 1.0f;
				const float clear[]{ exposure, exposure, exposure, exposure };
				commandList->ClearUnorderedAccessViewFloat(commandContext->exposureGpuUav->GetGPUDescriptorHandleForHeapStart(),
					commandContext->exposureCpuUav->GetCPUDescriptorHandleForHeapStart(), commandContext->manualExposure.get(), clear, 0, nullptr);
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(commandContext->manualExposure.get(),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				commandList->ResourceBarrier(1, &barrier);
			}

			ffx::DispatchDescUpscale dispatchParameters{};
			dispatchParameters.commandList = commandList;
			dispatchParameters.color = ffxApiGetResourceDX12(inputs[0], FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchParameters.depth = ffxApiGetResourceDX12(inputs[1], FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchParameters.motionVectors = ffxApiGetResourceDX12(inputs[2], FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchParameters.exposure = runtimeUpscalerAutoExposure ? FfxApiResource({}) :
				ffxApiGetResourceDX12(commandContext->manualExposure.get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchParameters.reactive = ffxApiGetResourceDX12(inputs[3], FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchParameters.transparencyAndComposition = ffxApiGetResourceDX12(inputs[4], FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchParameters.output = ffxApiGetResourceDX12(outputResource, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
			dispatchParameters.jitterOffset.x = native ? native->temporal.jitterX : -upscaling.jitter.x;
			dispatchParameters.jitterOffset.y = native ? native->temporal.jitterY : -upscaling.jitter.y;
			dispatchParameters.motionVectorScale = { a_motionVectorScaleX, a_motionVectorScaleY };
			dispatchParameters.renderSize = { a_renderWidth, a_renderHeight };
			dispatchParameters.upscaleSize = { a_displayWidth, a_displayHeight };
			dispatchParameters.enableSharpening = globals::features::dx12Control.GetActiveMode() != DX12Native::RendererMode::FullNative || upscaling.settings.nativeFsrSharpen;
			dispatchParameters.sharpness = a_sharpness;
			dispatchParameters.frameTimeDelta = native ? native->temporal.frameTimeMs : *globals::game::deltaTime * 1000.f;
			dispatchParameters.preExposure = native ? native->temporal.preExposure : globals::state->preExposure;
			// A continuous camera does not imply a continuous upscaler. A
			// missing dispatch or a raw presentation breaks FSR reprojection.
			const bool nativeGap = native && (a_native->identity.generation != runtimeLastNativeIdentity.generation ||
				a_native->identity.frame - runtimeLastNativeIdentity.frame != 1u);
			dispatchParameters.reset = a_compatibility || nativeGap || (native && native->resetHistory) ||
				runtimeLastNativeDispatch != (native != nullptr) || runtimeLastCompatibilityDispatch != a_compatibility ||
				(state->IsMainOrLoadingMenuOpen() && !upscaling.menuCameraMVsValid);
			dispatchParameters.cameraNear = native ? native->temporal.nearPlane : *globals::game::cameraNear;
			dispatchParameters.cameraFar = native ? native->temporal.farPlane : *globals::game::cameraFar;
			dispatchParameters.cameraFovAngleVertical = native ? native->temporal.verticalFov : Util::GetVerticalFOVRad();
			dispatchParameters.viewSpaceToMetersFactor = 0.01428222656f;
			dispatchParameters.flags = 0;
			const bool runtimeFallbackReset = runtimeFallbackResetDispatchesRemaining > 0;
			dispatchParameters.reset = dispatchParameters.reset || runtimeFallbackReset;

			DWORD faultCode = 0;
			const bool dispatchCompleted = Util::SehGuarded(
				[&] { dispatchOk = ffx::Dispatch(runtimeUpscalerContexts[a_contextIndex], dispatchParameters) == ffx::ReturnCode::Ok; },
				&faultCode);
			if (!dispatchCompleted) {
				commandContext->fenceValue = 0;
				runtimeFallbackResetDispatchesRemaining = std::max(runtimeFallbackResetDispatchesRemaining, runtimeUpscalerContextCount);
				QuarantineRuntimeUpscalerForSession("runtime upscaler dispatch fault");
				logger::critical("[FidelityFX] Runtime upscaler dispatch faulted for eye {} (exception 0x{:08X}); the provider will not be used again this session", a_contextIndex, static_cast<uint32_t>(faultCode));
				return false;
			}
			if (dispatchOk && runtimeFallbackReset)
				runtimeFallbackResetDispatchesRemaining--;

			if (!dispatchOk) {
				// A non-OK/faulted dispatch doesn't necessarily throw, so it would otherwise
				// bypass this function's catch blocks (and their quarantine) entirely.
				const HRESULT deviceRemovedReason = swapChain.d3d12Device ? swapChain.d3d12Device->GetDeviceRemovedReason() : S_OK;
				if (FAILED(deviceRemovedReason)) {
					QuarantineRuntimeUpscalerForSession(std::format("runtime upscaler D3D12 device removed: 0x{:08X}", static_cast<uint32_t>(deviceRemovedReason)).c_str());
				} else {
					logger::error("[FidelityFX] Runtime upscaler dispatch returned a failure code");
				}
			}

			if (!runtimeUpscalerAutoExposure) {
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(commandContext->manualExposure.get(),
					D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				commandList->ResourceBarrier(1, &barrier);
			}
			for (auto& barrier : beginBarriers)
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			commandList->ResourceBarrier(static_cast<UINT>(beginBarriers.size()), beginBarriers.data());

			DX::ThrowIfFailed(commandList->Close());

			ID3D12CommandList* commandListsToExecute[] = { commandList };
			const uint64_t d3d12SubmitFence = submitFence.Next();
			swapChain.commandQueue->ExecuteCommandLists(1, commandListsToExecute);
			commandListSubmitted = true;
			DX::ThrowIfFailed(swapChain.commandQueue->Signal(submitFence.fence12.get(), d3d12SubmitFence));
			commandContext->fenceValue = d3d12SubmitFence;
			commandFenceTracked = true;
			// Only shared output needs the reverse wait. The native fence cannot
			// be advanced by DX11, so native allocator and guide retirement is independent.
			if (!directOutput)
				DX::ThrowIfFailed(swapChain.d3d11Context->Wait(runtimeFence.fence11.get(), d3d12SubmitFence));

			if (dispatchOk && directOutput) {
				// The present queue consumes the DX12 result directly; the engine's
				// output texture was used only to describe the desired allocation.
				dispatchOk = swapChain.PublishNativeScene(a_native->identity.frame,
					outputResource, submitFence.fence12.get(), d3d12SubmitFence);
			} else if (dispatchOk) {
				const uint32_t copyWidth = std::min({ a_displayWidth, outputDesc.Width, runtimeOutputSharedDesc.Width });
				const uint32_t copyHeight = std::min({ a_displayHeight, outputDesc.Height, runtimeOutputSharedDesc.Height });
				if (!copyWidth || !copyHeight) {
					dispatchOk = false;
				} else {
					D3D11_BOX outputBox{};
					outputBox.left = 0;
					outputBox.top = 0;
					outputBox.front = 0;
					outputBox.right = copyWidth;
					outputBox.bottom = copyHeight;
					outputBox.back = 1;
					swapChain.d3d11Context->CopySubresourceRegion(a_output, 0, 0, 0, 0, runtimeOutputShared[a_contextIndex]->resource11, 0, &outputBox);
				}
			}
		}
	} catch (const std::exception& e) {
		if (!commandListSubmitted) {
			commandContext->fenceValue = 0;
		} else if (!commandFenceTracked) {
			try {
				const uint64_t rescueFence = submitFence.Next();
				DX::ThrowIfFailed(swapChain.commandQueue->Signal(submitFence.fence12.get(), rescueFence));
				commandContext->fenceValue = rescueFence;
				if (!directOutput)
					DX::ThrowIfFailed(swapChain.d3d11Context->Wait(runtimeFence.fence11.get(), rescueFence));
			} catch (...) {
				// A submitted allocator must never be treated as idle without a fence.
				commandContext->fenceValue = UINT64_MAX;
			}
		}
		dispatchOk = false;
		QuarantineRuntimeUpscalerForSession(std::format("runtime upscaler dispatch threw: {}", e.what()).c_str());
	} catch (...) {
		if (!commandListSubmitted) {
			commandContext->fenceValue = 0;
		} else if (!commandFenceTracked) {
			try {
				const uint64_t rescueFence = submitFence.Next();
				DX::ThrowIfFailed(swapChain.commandQueue->Signal(submitFence.fence12.get(), rescueFence));
				commandContext->fenceValue = rescueFence;
				if (!directOutput)
					DX::ThrowIfFailed(swapChain.d3d11Context->Wait(runtimeFence.fence11.get(), rescueFence));
			} catch (...) {
				// A submitted allocator must never be treated as idle without a fence.
				commandContext->fenceValue = UINT64_MAX;
			}
		}
		dispatchOk = false;
		QuarantineRuntimeUpscalerForSession("runtime upscaler dispatch threw an unknown exception");
	}

	if (native && commandListSubmitted) {
		const auto dependency = DX12Native::FencePoint(submitFence.fence12.get(),
			commandContext->fenceValue ? commandContext->fenceValue : UINT64_MAX);
		DX12Native::RetireAfterFences(*a_native, swapChain.d3d12Device, { dependency });
	}
	if (dispatchOk) {
		runtimeLastNativeDispatch = native != nullptr;
		runtimeLastNativeIdentity = native ? a_native->identity : NativeComposite::FrameIdentity{};
		runtimeLastCompatibilityDispatch = a_compatibility;
	}
	return dispatchOk;
}

void FidelityFX::DiscardStaleNativeFrameGeneration(uint32_t frame)
{
	if (nativeFGFrame && nativeFGFrame->identity.frame != frame)
		nativeFGFrame.reset(); // Not submitted: ownership transfers at the present boundary.
}

bool FidelityFX::PrepareNativeFrameGeneration(const NativeComposite::Output& a_native)
{
	auto& swapChain = globals::features::upscaling.dx12SwapChain;
	const auto* guides = a_native.upscale ? &*a_native.upscale : nullptr;
	nativeFGFrame.reset();
	nativeFGRenderWidth = nativeFGRenderHeight = 0;
	if (!guides || guides->resetHistory || !a_native.extent.Valid() ||
		!guides->ready || !a_native.fenceValue || a_native.fenceValue == UINT64_MAX ||
		guides->ready->GetCompletedValue() == UINT64_MAX ||
		!swapChain.d3d12Device || !swapChain.commandQueue)
		return false;

	// Use NC's producer-owned native guides directly. No duplicate display-sized
	// interop textures, copy command list, or D3D11 synchronization is required.
	const std::array sources{
		guides->resources[static_cast<size_t>(NativeComposite::UpscaleInput::Depth)].get(),
		guides->resources[static_cast<size_t>(NativeComposite::UpscaleInput::Motion)].get()
	};
	const std::array formats{ DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT };
	for (size_t i = 0; i < sources.size(); ++i) {
		auto* source = sources[i];
		winrt::com_ptr<ID3D12Device> owner;
		if (!source || FAILED(source->GetDevice(IID_PPV_ARGS(owner.put()))) ||
			owner.get() != swapChain.d3d12Device.get())
			return false;
		const auto desc = source->GetDesc();
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Format != formats[i] ||
			desc.Width != a_native.extent.width || desc.Height != a_native.extent.height ||
			desc.SampleDesc.Count != 1)
			return false;
	}
	if (FAILED(swapChain.commandQueue->Wait(guides->ready.get(), a_native.fenceValue)))
		return false;
	nativeFGFrame = std::make_shared<const NativeComposite::Output>(a_native);
	nativeFGRenderWidth = a_native.extent.width;
	nativeFGRenderHeight = a_native.extent.height;
	nativeFGTemporal = guides->temporal;
	return true;
}

void FidelityFX::RetireNativeFrameGeneration(ID3D12Fence* fence, uint64_t value)
{
	if (nativeFGFrame) {
		auto& swapChain = globals::features::upscaling.dx12SwapChain;
		DX12Native::RetireAfterFences(std::exchange(nativeFGFrame, std::shared_ptr<const NativeComposite::Output>{}), swapChain.d3d12Device,
			{ DX12Native::FencePoint(fence, value) });
	}
}

bool FidelityFX::UpscaleNativeFrame(const NativeComposite::Output* a_native, ID3D11Resource* a_color, ID3D11Resource* a_output,
	uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_displayWidth, uint32_t a_displayHeight,
	float a_sharpness, bool a_compatibility)
{
	if (globals::game::isVR || globals::features::dx12Control.GetActiveMode() != DX12Native::RendererMode::FullNative ||
		(!a_compatibility && (!a_native || !a_native->upscale)) || !NativeRuntimeAvailable())
		return false;
	const auto version = ShouldRequestRuntimeUpgrade() ? kRuntimePreferredVersion : Fsr3Version;
	try {
		if (EnsureRuntimeUpscalerContexts(a_displayWidth, a_displayHeight, a_displayWidth, a_displayHeight, 1, version) &&
			DispatchRuntimeUpscalerSingle(0, a_color, nullptr, nullptr, nullptr, nullptr, a_output,
				a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, float(a_renderWidth), float(a_renderHeight),
				a_sharpness, a_native, a_compatibility)) {
			RecordRuntimeUpscalerFramePath(GetRuntimeUpscalerProviderFramePath(version));
			return true;
		}
	} catch (const std::exception& e) {
		logger::warn("[FidelityFX] Native input dispatch unavailable: {}", e.what());
	}
	nativeRuntimeFailed = true;
	logger::warn("[FidelityFX] Full Native runtime FSR unavailable; returning to native display resolution without host FSR");
	return false;
}

bool FidelityFX::UpscaleRegion(uint32_t a_contextIndex, ID3D11Resource* a_color, ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
	ID3D11Resource* a_reactiveMask, ID3D11Resource* a_transparencyCompositionMask, ID3D11Resource* a_output,
	uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_displayWidth, uint32_t a_displayHeight,
	float a_motionVectorScaleX, float a_motionVectorScaleY, float a_sharpness, bool a_forceHostPath)
{
	if (!a_color || !a_depth || !a_motionVectors || !a_reactiveMask || !a_transparencyCompositionMask || !a_output ||
		!a_renderWidth || !a_renderHeight || !a_displayWidth || !a_displayHeight) {
		return false;
	}

	// Snapshot before this eye's own dispatch -- and before the quarantine teardown below,
	// which clears the frame-path tracking this reads -- so it reflects only a sibling eye.
	const bool runtimeAlreadyUsedThisFrame = WasRuntimeUpscalerUsedThisFrame();

	// A quarantined provider's contexts/resources are never dispatched into again; release
	// them at this natural per-call boundary rather than inside the exception handler that
	// discovered the quarantine, where GPU/command-list state is mid-teardown already.
	if (runtimeUpscalerQuarantined && HasRuntimeUpscalerResources())
		ResetRuntimeUpscalerResources(false);

	const bool runtimeUpgradeRequested = !a_forceHostPath && ShouldRequestRuntimeUpgrade();
	const bool runtimeRequested = !a_forceHostPath && (runtimeUpgradeRequested || ShouldUseRuntimeUpscalerForFSR());
	const uint32_t requestedRuntimeVersion = runtimeUpgradeRequested ? kRuntimePreferredVersion : Fsr3Version;
	const bool splitPerEyeContexts = UseSplitPerEyeFSRContexts();
	const uint32_t runtimeContextCount = splitPerEyeContexts ? 2u : 1u;
	const bool runtimeSelected = runtimeRequested && CanUseRuntimeUpscalerPath();

	if (runtimeSelected) {
		auto state = globals::state;
		if (!state)
			return false;

		// Mirror the host VR path: keep runtime contexts/resources sized for the largest
		// per-eye display bounds so render-scale quality changes do not force DX11<->DX12
		// runtime context/shared-resource churn.
		const bool useFullRenderBounds = splitPerEyeContexts || runtimeUpgradeRequested;
		const uint32_t fullRenderWidth = useFullRenderBounds ? a_displayWidth : a_renderWidth;
		const uint32_t fullRenderHeight = useFullRenderBounds ? a_displayHeight : a_renderHeight;

		auto tryRuntimeUpscaler = [&](uint32_t a_requestedVersion, uint32_t a_fullRenderWidth, uint32_t a_fullRenderHeight) {
			try {
				if (EnsureRuntimeUpscalerContexts(a_fullRenderWidth, a_fullRenderHeight, a_displayWidth, a_displayHeight, runtimeContextCount, a_requestedVersion) &&
					DispatchRuntimeUpscalerSingle(
						a_contextIndex,
						a_color,
						a_depth,
						a_motionVectors,
						a_reactiveMask,
						a_transparencyCompositionMask,
						a_output,
						a_renderWidth,
						a_renderHeight,
						a_displayWidth,
						a_displayHeight,
						a_motionVectorScaleX,
						a_motionVectorScaleY,
						a_sharpness)) {
					RecordRuntimeUpscalerFramePath(GetRuntimeUpscalerProviderFramePath(a_requestedVersion));
					return true;
				}
			} catch (const std::exception& e) {
				QuarantineRuntimeUpscalerForSession(std::format("runtime upscaler context/resource setup threw: {}", e.what()).c_str());
			} catch (...) {
				QuarantineRuntimeUpscalerForSession("runtime upscaler context/resource setup threw an unknown exception");
			}

			return false;
		};

		if (tryRuntimeUpscaler(requestedRuntimeVersion, fullRenderWidth, fullRenderHeight))
			return true;

		// Try the runtime FSR3 provider in the upscaler DLL before falling back to the host SDK.
		// CanUseRuntimeUpscalerPath() re-check: the upgrade attempt above may have just quarantined
		// the provider, which must stop this fallback from dispatching into it too.
		if (runtimeUpgradeRequested && ShouldUseRuntimeUpscalerForFSR() && CanUseRuntimeUpscalerPath()) {
			LatchRuntimeUpgradeFailure();
			runtimeFallbackResetDispatchesRemaining = std::max(runtimeFallbackResetDispatchesRemaining, runtimeContextCount);
			const uint32_t fallbackRenderWidth = splitPerEyeContexts ? fullRenderWidth : a_renderWidth;
			const uint32_t fallbackRenderHeight = splitPerEyeContexts ? fullRenderHeight : a_renderHeight;
			if (tryRuntimeUpscaler(Fsr3Version, fallbackRenderWidth, fallbackRenderHeight))
				return true;
		}

		if (!runtimeUpscalerFailureLatched) {
			runtimeFallbackResetDispatchesRemaining = std::max(runtimeFallbackResetDispatchesRemaining, runtimeContextCount);
		}
		LatchRuntimeUpscalerFailure();

		// A sibling eye already published a runtime-provider frame; falling through to host
		// FSR3 here would present an unretractable mixed-provider stereo pair. Drop this eye
		// instead -- the caller skips finalizing the frame when any eye fails.
		if (runtimeAlreadyUsedThisFrame)
			return false;
	}

	// Defense in depth: CanUseRuntimeUpscalerPath() latching mid-frame (e.g. this eye's own
	// failure above) must not let an eye that never attempted the runtime path mix providers
	// with a sibling eye that already succeeded through it this same frame.
	if (!runtimeSelected && runtimeAlreadyUsedThisFrame)
		return false;

	if (!runtimeRequested)
		runtimeFallbackResetDispatchesRemaining = 0;

	// std::size(fsrContext) is always 2; only fsrContext[0] is initialized in flat mode
	// (CreateFSRResources' numContexts), so check against the actually-created count.
	const uint32_t hostContextCount = Util::EyeCount();
	if (!fsrScratchBuffer || a_contextIndex >= hostContextCount)
		return false;

	auto context = globals::d3d::context;
	auto state = globals::state;
	if (!context || !state)
		return false;

	auto& upscaling = globals::features::upscaling;
	auto jitter = upscaling.jitter;
	const auto fallbackFramePath =
		runtimeRequested ? RuntimeUpscalerFramePath::kHostFsr31Fallback : RuntimeUpscalerFramePath::kHostFsr31;
	RecordRuntimeUpscalerFramePath(fallbackFramePath);

	CS_GPU_PASS_INDEXED(globals::game::isVR ? 1 + a_contextIndex : 0,
		"Upscaling::HostFsr3Dispatch", "Upscaling::HostFsr3Dispatch Eye 0", "Upscaling::HostFsr3Dispatch Eye 1");

	FfxFsr3DispatchUpscaleDescription dispatchParameters{};
	dispatchParameters.commandList = ffxGetCommandListDX11(context);
	dispatchParameters.color = ffxGetResource(a_color, L"FSR3_Input_OutputColor");
	dispatchParameters.depth = ffxGetResource(a_depth, L"FSR3_InputDepth");
	dispatchParameters.motionVectors = ffxGetResource(a_motionVectors, L"FSR3_InputMotionVectors");
	dispatchParameters.exposure = ffxGetResource(nullptr, L"FSR3_InputExposure");
	dispatchParameters.upscaleOutput = ffxGetResource(a_output, L"FSR3_OutputColor");
	dispatchParameters.reactive = ffxGetResource(a_reactiveMask, L"FSR3_InputReactiveMap");
	dispatchParameters.transparencyAndComposition = ffxGetResource(a_transparencyCompositionMask, L"FSR3_TransparencyAndCompositionMap");
	dispatchParameters.motionVectorScale.x = a_motionVectorScaleX;
	dispatchParameters.motionVectorScale.y = a_motionVectorScaleY;
	dispatchParameters.renderSize.width = a_renderWidth;
	dispatchParameters.renderSize.height = a_renderHeight;
	// Left zero-initialized, the SDK defaults upscaleSize to the full eye --
	// a foveated crop dispatch needs its own output extent here, or FSR3
	// reconstructs the crop magnified onto the full-eye canvas.
	dispatchParameters.upscaleSize.width = a_displayWidth;
	dispatchParameters.upscaleSize.height = a_displayHeight;
	dispatchParameters.jitterOffset.x = -jitter.x;
	dispatchParameters.jitterOffset.y = -jitter.y;
	dispatchParameters.frameTimeDelta = *globals::game::deltaTime * 1000.f;
	dispatchParameters.cameraFar = *globals::game::cameraFar;
	dispatchParameters.cameraNear = *globals::game::cameraNear;
	dispatchParameters.enableSharpening = true;
	dispatchParameters.sharpness = a_sharpness;
	// Narrows FOV by the crop's height fraction (a no-op ratio of 1.0 when uncropped);
	// FSR3 has no principal-point field, so an off-center crop still gets a centered FOV.
	const float verticalFovFull = Util::GetVerticalFOVRad();
	const float cropHeightFraction = a_motionVectorScaleY > 0.0f ? (float)a_renderHeight / a_motionVectorScaleY : 1.0f;
	dispatchParameters.cameraFovAngleVertical = 2.0f * std::atan(std::tan(verticalFovFull * 0.5f) * cropHeightFraction);
	dispatchParameters.viewSpaceToMetersFactor = 0.01428222656f;
	const bool runtimeFallbackReset = runtimeRequested && runtimeFallbackResetDispatchesRemaining > 0;
	if (runtimeFallbackReset)
		runtimeFallbackResetDispatchesRemaining--;
	dispatchParameters.reset = (state->IsMainOrLoadingMenuOpen() && !upscaling.menuCameraMVsValid) || runtimeFallbackReset;
	dispatchParameters.preExposure = globals::state->preExposure;
	dispatchParameters.flags = 0;

	bool hostDispatchOk = false;
	DWORD faultCode = 0;
	if (!Util::SehGuarded(
			[&] { hostDispatchOk = ffxFsr3ContextDispatchUpscale(&fsrContext[a_contextIndex], &dispatchParameters) == FFX_OK; },
			&faultCode)) {
		static std::once_flag hostFaultLogged;
		std::call_once(hostFaultLogged, [&] {
			logger::error("[FidelityFX] Host FSR3 dispatch faulted for eye {} (exception 0x{:08X})", a_contextIndex, static_cast<uint32_t>(faultCode));
		});
	}

	return hostDispatchOk;
}

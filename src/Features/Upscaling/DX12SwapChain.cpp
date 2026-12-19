#include "DX12SwapChain.h"

#include <FidelityFX/api/include/dx12/ffx_api_dx12.hpp>
#include <algorithm>
#include <chrono>
#include <dxgi1_6.h>
#include <utility>

#include "../../State.h"
#include "../HDRDisplay.h"
#include "RE/T/TweenMenu.h"
#include "RE/U/UI.h"
#include "../DX12/DX12Control.h"
#include "../DX12/DX12GpuRetirement.h"
#include "../ScreenshotFeature.h"
#include "../Upscaling.h"
#include "FidelityFX.h"
#include "Hooks.h"
#include "Streamline.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"

/** @brief Drains queued presents before releasing Anti-Lag state, retaining it if draining fails. */
DX12SwapChain::~DX12SwapChain()
{
	const bool released = CS::AntiLag2::Shutdown(antiLag2Context, [] {
			auto& fidelityFX = globals::features::upscaling.fidelityFX;
			if (!fidelityFX.swapChainContext)
				return true;
			ffx::DispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
			return ffxModule.Dispatch && ffx::Dispatch(fidelityFX.swapChainContext, wait) == ffx::ReturnCode::Ok; }, [this] {
			if (globals::features::upscaling.fidelityFX.swapChainContext) {
				antiLag2Enabled = false;
				if (swapChain)
					PublishAntiLag2SwapChainData();
			} });
	if (!released)
		logger::warn("[AntiLag2] Shutdown drain failed; retaining context and driver interface");
}

/** @brief Initializes Anti-Lag on the persistent D3D12 device and records driver availability. */
void DX12SwapChain::InitializeAntiLag2()
{
	const HRESULT hr = CS::AntiLag2::InitializeContext(antiLag2Context, d3d12Device.get(), AMD::AntiLag2DX12::Initialize);
	logger::info("[AntiLag2] Initialize hr=0x{:08X} available={}", static_cast<unsigned int>(hr), hr == S_OK);
}

/** @brief Applies session-enabled Anti-Lag latency reduction before input with FPS limiting disabled. */
void DX12SwapChain::UpdateAntiLag2BeforeInput()
{
	if (!antiLag2Context)
		return;
	const HRESULT hr = CS::AntiLag2::Update(antiLag2Context.get(), true);
	antiLag2Enabled = antiLag2Context->m_enabled;
	if (FAILED(hr) && !std::exchange(antiLag2UpdateFailureLogged, true))
		logger::warn("[AntiLag2] Update failed: {}", DX::com_exception(hr).what());
}

/** @brief Publishes the Anti-Lag context and enabled state through the FSR swap-chain handshake. */
void DX12SwapChain::PublishAntiLag2SwapChainData()
{
	struct AntiLag2Data
	{
		AMD::AntiLag2DX12::Context* context;
		bool enabled;
	};
	const AntiLag2Data data{ antiLag2Context.get(), antiLag2Enabled };
	static constexpr GUID kFfxAntiLag2Data = { 0x5083ae5b, 0x8070, 0x4fca, { 0x8e, 0xe5, 0x35, 0x82, 0xdd, 0x36, 0x7d, 0x13 } };
	const HRESULT hr = swapChain->SetPrivateData(kFfxAntiLag2Data, sizeof(data), &data);
	if (FAILED(hr) && !std::exchange(antiLag2PrivateDataFailureLogged, true))
		logger::warn("[AntiLag2] FFX private-data handshake failed: {}", DX::com_exception(hr).what());
}

/** @brief Marks rendering completion for Anti-Lag before the swap chain presents. */
void DX12SwapChain::MarkAntiLag2EndOfFrame()
{
	if (!antiLag2Enabled)
		return;
	const HRESULT hr = AMD::AntiLag2DX12::MarkEndOfFrameRendering(antiLag2Context.get());
	if (FAILED(hr) && !std::exchange(antiLag2MarkFailureLogged, true))
		logger::warn("[AntiLag2] End-of-frame marker failed: {}", DX::com_exception(hr).what());
}

void DX12SwapChain::CreateD3D12Device(IDXGIAdapter* a_adapter)
{
	// Idempotent: the DLSS-G probe binds Streamline to this device; a second call from
	// the FSR path must not replace it out from under that binding.
	if (d3d12Device)
		return;

	DX::ThrowIfFailed(D3D12CreateDevice(a_adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d12Device)));

	D3D12_COMMAND_QUEUE_DESC queueDesc = {};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	queueDesc.NodeMask = 0;

	DX::ThrowIfFailed(d3d12Device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&commandQueue)));
	commandQueue->SetName(L"DX12SwapChain::CommandQueue");

	for (UINT i = 0; i < kMaxBackBuffers; i++) {
		DX::ThrowIfFailed(d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandAllocators[i])));
		DX::ThrowIfFailed(d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commandAllocators[i].get(), nullptr, IID_PPV_ARGS(&commandLists[i])));
		commandLists[i]->Close();
	}
}

void DX12SwapChain::ReleaseD3D12Device()
{
	for (UINT i = 0; i < kMaxBackBuffers; i++) {
		commandLists[i] = nullptr;
		commandAllocators[i] = nullptr;
	}
	commandQueue = nullptr;
	if (auto* device = d3d12Device.detach())
		logger::info("[DX12SwapChain] Released unused D3D12 device ({} references remain)", device->Release());
}

void DX12SwapChain::CreateSwapChain(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC a_swapChainDesc, bool useFidelitySwapChain)
{
	CreateD3D12Device(adapter);
	if (useFidelitySwapChain)
		InitializeAntiLag2();

	winrt::com_ptr<IDXGIFactory4> dxgiFactory;
	DX::ThrowIfFailed(adapter->GetParent(IID_PPV_ARGS(dxgiFactory.put())));

	// Runtime format negotiation for swap chain
	DXGI_FORMAT attemptedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	DXGI_FORMAT negotiatedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	bool isVR = globals::game::isVR;
	bool fallbackUsed = false;

	// Test R10G10B10A2 support (applies to both VR and non-VR for HDR capability)
	D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport = { DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_FORMAT_SUPPORT1_RENDER_TARGET, D3D12_FORMAT_SUPPORT2_NONE };
	if (SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport, sizeof(formatSupport)))) {
		if ((formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0) {
			logger::warn("[DX12SwapChain] R10G10B10A2_UNORM not supported as render target, falling back to R8G8B8A8_UNORM");
			negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
			fallbackUsed = true;
		} else if (isVR) {
			logger::info("[DX12SwapChain] VR detected with R10G10B10A2_UNORM support, attempting HDR");
		}
	} else {
		logger::warn("[DX12SwapChain] CheckFeatureSupport failed for R10G10B10A2_UNORM, falling back to R8G8B8A8_UNORM");
		negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
		fallbackUsed = true;
	}

	logger::info("[DX12SwapChain] Swap chain format negotiation: attempted={}, negotiated={}, VR={}, fallback={}",
		static_cast<uint32_t>(attemptedFormat),
		static_cast<uint32_t>(negotiatedFormat),
		isVR ? "true" : "false",
		fallbackUsed ? "true" : "false");

	swapChainDesc = {};
	swapChainDesc.Width = a_swapChainDesc.BufferDesc.Width;
	swapChainDesc.Height = a_swapChainDesc.BufferDesc.Height;
	swapChainDesc.Format = negotiatedFormat;
	swapChainDesc.SampleDesc.Count = 1;
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	backBufferCount = 2;
	swapChainDesc.BufferCount = 2;
	swapChainDesc.SwapEffect = a_swapChainDesc.SwapEffect;
	swapChainDesc.Flags = a_swapChainDesc.Flags;

	ffx::CreateContextDescFrameGenerationSwapChainForHwndDX12 ffxSwapChainDesc{};

	ffxSwapChainDesc.desc = &swapChainDesc;
	ffxSwapChainDesc.dxgiFactory = dxgiFactory.get();
	ffxSwapChainDesc.fullscreenDesc = nullptr;
	ffxSwapChainDesc.gameQueue = commandQueue.get();
	ffxSwapChainDesc.hwnd = a_swapChainDesc.OutputWindow;
	ffxSwapChainDesc.swapchain = &swapChain;

	auto& fidelityFX = globals::features::upscaling.fidelityFX;

	if (useFidelitySwapChain) {
		if (ffx::CreateContext(fidelityFX.swapChainContext, nullptr, ffxSwapChainDesc) != ffx::ReturnCode::Ok || !swapChain) {
			logger::critical("[FidelityFX] Failed to create swap chain context!");
			DX::ThrowIfFailed(E_FAIL);
		}
	} else {
		DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
		fullscreen.RefreshRate = a_swapChainDesc.BufferDesc.RefreshRate;
		fullscreen.ScanlineOrdering = a_swapChainDesc.BufferDesc.ScanlineOrdering;
		fullscreen.Scaling = a_swapChainDesc.BufferDesc.Scaling;
		fullscreen.Windowed = a_swapChainDesc.Windowed;
		winrt::com_ptr<IDXGISwapChain1> ordinary;
		DX::ThrowIfFailed(dxgiFactory->CreateSwapChainForHwnd(commandQueue.get(), a_swapChainDesc.OutputWindow,
			&swapChainDesc, fullscreen.Windowed ? nullptr : &fullscreen, nullptr, ordinary.put()));
		DX::ThrowIfFailed(ordinary->QueryInterface(IID_PPV_ARGS(&swapChain)));
	}

	DX::ThrowIfFailed(swapChain->GetBuffer(0, IID_PPV_ARGS(&swapChainBuffers[0])));
	DX::ThrowIfFailed(swapChain->GetBuffer(1, IID_PPV_ARGS(&swapChainBuffers[1])));

	frameIndex = swapChain->GetCurrentBackBufferIndex();

	// Set color space based on HDR Display feature state and negotiated format
	auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
	bool enableHDR = hdr && hdr->settings.enableHDR;
	// Only set HDR color space if not falling back to SDR format
	SetColorSpace(enableHDR && !fallbackUsed);

	if (useFidelitySwapChain)
		fidelityFX.SetupFrameGeneration();
}

void DX12SwapChain::CreateSwapChainDirect(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	CreateD3D12Device(adapter);

	IDXGIFactory4* factoryRaw{};
	DX::ThrowIfFailed(adapter->GetParent(IID_PPV_ARGS(&factoryRaw)));

	// CreateSwapChainForHwnd must go through the SL-upgraded factory (a mandatory manual
	// hook), or Streamline never recognizes the swap chain as its own.
	auto& streamlineDX12 = globals::features::upscaling.streamlineDX12;
	if (streamlineDX12.slUpgradeInterface)
		streamlineDX12.slUpgradeInterface((void**)&factoryRaw);
	winrt::com_ptr<IDXGIFactory4> dxgiFactory;
	dxgiFactory.attach(factoryRaw);

	DXGI_FORMAT attemptedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	DXGI_FORMAT negotiatedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	bool fallbackUsed = false;

	D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport = { DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_FORMAT_SUPPORT1_RENDER_TARGET, D3D12_FORMAT_SUPPORT2_NONE };
	if (SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport, sizeof(formatSupport)))) {
		if ((formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0) {
			logger::warn("[DX12SwapChain] R10G10B10A2_UNORM not supported as render target, falling back to R8G8B8A8_UNORM");
			negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
			fallbackUsed = true;
		}
	} else {
		logger::warn("[DX12SwapChain] CheckFeatureSupport failed for R10G10B10A2_UNORM, falling back to R8G8B8A8_UNORM");
		negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
		fallbackUsed = true;
	}

	logger::info("[DX12SwapChain] Direct swap chain format negotiation: attempted={}, negotiated={}, fallback={}",
		static_cast<uint32_t>(attemptedFormat),
		static_cast<uint32_t>(negotiatedFormat),
		fallbackUsed ? "true" : "false");

	swapChainDesc = {};
	swapChainDesc.Width = a_swapChainDesc.BufferDesc.Width;
	swapChainDesc.Height = a_swapChainDesc.BufferDesc.Height;
	swapChainDesc.Format = negotiatedFormat;
	swapChainDesc.SampleDesc.Count = 1;
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	// The SL pacer holds one backbuffer for composition while flipping generated frames; a
	// two-buffer chain leaves it no slack. Sized from the hardware multiplier, not the live
	// setting, because this runs before user settings are loaded.
	backBufferCount = std::clamp<UINT>(streamlineDX12.dlssgMaxFramesToGenerate + 2, 3, kMaxBackBuffers);
	swapChainDesc.BufferCount = backBufferCount;
	swapChainDesc.SwapEffect = a_swapChainDesc.SwapEffect;
	// No FRAME_LATENCY_WAITABLE_OBJECT: waiting on it serializes presents to one in
	// flight, which makes the SL pacer drop every interpolated frame.
	swapChainDesc.Flags = a_swapChainDesc.Flags & ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

	winrt::com_ptr<IDXGISwapChain1> swapChain1;
	DX::ThrowIfFailed(dxgiFactory->CreateSwapChainForHwnd(
		commandQueue.get(),
		a_swapChainDesc.OutputWindow,
		&swapChainDesc,
		nullptr,
		nullptr,
		swapChain1.put()));

	DX::ThrowIfFailed(swapChain1->QueryInterface(IID_PPV_ARGS(&swapChain)));

	for (UINT i = 0; i < backBufferCount; i++) {
		DX::ThrowIfFailed(swapChain->GetBuffer(i, IID_PPV_ARGS(&swapChainBuffers[i])));
		const std::wstring bufferName = L"DX12SwapChain::DirectBackBuffer[" + std::to_wstring(i) + L"]";
		swapChainBuffers[i]->SetName(bufferName.c_str());
	}

	frameIndex = swapChain->GetCurrentBackBufferIndex();

	auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
	bool enableHDR = hdr && hdr->settings.enableHDR;
	SetColorSpace(enableHDR && !fallbackUsed);

	useDLSSG = true;
	logger::info("[DX12SwapChain] Created direct swap chain for DLSS-G ({}x{})", swapChainDesc.Width, swapChainDesc.Height);
}

namespace
{
	struct AntiLag2SwapChainProxy final : DXGISwapChainProxy
	{
		using DXGISwapChainProxy::DXGISwapChainProxy;
		HRESULT STDMETHODCALLTYPE Present(UINT syncInterval, UINT flags) override
		{
			return globals::features::upscaling.dx12SwapChain.PresentWithAntiLag2(syncInterval, flags);
		}
	};
}

void DX12SwapChain::CreateInterop()
{
	interopFence.Create(d3d12Device.get(), d3d11Device.get(), "DX12SwapChain::InteropFence");

	RecreateWrappedResources(swapChainDesc);
	if (antiLag2Context && !CS::AntiLag2::InstallInputHook(antiLag2Context, Hooks::InstallBeforeInputPoll)) {
		logger::warn("[AntiLag2] Input hook installation failed; leaving Anti-Lag disabled");
	}
	if (antiLag2Context) {
		swapChainProxy = new AntiLag2SwapChainProxy(swapChain);
	} else
		swapChainProxy = new DXGISwapChainProxy(swapChain);
}

void DX12SwapChain::RecreateWrappedResources(const DXGI_SWAP_CHAIN_DESC1& desc)
{
	D3D11_TEXTURE2D_DESC texDesc11{};
	texDesc11.Width = desc.Width;
	texDesc11.Height = desc.Height;
	texDesc11.MipLevels = 1;
	texDesc11.ArraySize = 1;
	texDesc11.Format = desc.Format;
	texDesc11.SampleDesc.Count = 1;
	texDesc11.SampleDesc.Quality = 0;
	texDesc11.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;

	// Build both replacements before releasing the active resources so a failed
	// allocation cannot leave the proxy with only half of its interop textures.
	auto newSwapChainBuffer = std::make_unique<WrappedResource>(texDesc11, d3d11Device.get(), d3d12Device.get(), "DX12SwapChain::SwapChainBuffer");

	// UI buffer uses R8G8B8A8_UNORM - vanilla UI is SDR and 8-bit precision
	texDesc11.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	auto newUiBuffer = std::make_unique<WrappedResource>(texDesc11, d3d11Device.get(), d3d12Device.get(), "DX12SwapChain::UIBuffer");

	delete swapChainBufferWrapped;
	delete uiBufferWrapped;
	for (auto& copy : dlssgInputCopies)
		RetireDLSSGInputCopy(copy);
	swapChainBufferWrapped = newSwapChainBuffer.release();
	uiBufferWrapped = newUiBuffer.release();

	globals::features::upscaling.frameGenerationPrepared = false;

	const float clearColor[4]{};
	d3d11Context->ClearRenderTargetView(swapChainBufferWrapped->rtv, clearColor);
	d3d11Context->ClearRenderTargetView(uiBufferWrapped->rtv, clearColor);
	if (globals::features::dx12Control.GetActiveMode() == DX12Native::RendererMode::FullNative)
		CreateNativeUIComposition(desc.Format);
}

void DX12SwapChain::CreateNativeFrameGenerationUI()
{
	auto* ui = uiBufferWrapped->resource.get();
	const auto desc = ui->GetDesc();
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ DXGI_FORMAT_R8G8B8A8_UNORM };
	const auto required = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
	if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
		FAILED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
		(support.Support2 & required) != required)
		return;

	const auto cs = Util::FileHelpers::ReadBoundedBinary(
		Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "NativeFrameGenerationUI.dxil", 4 * 1024 * 1024);
	CD3DX12_DESCRIPTOR_RANGE range;
	range.Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
	CD3DX12_ROOT_PARAMETER parameters[2];
	parameters[0].InitAsDescriptorTable(1, &range);
	parameters[1].InitAsConstants(sizeof(HDRTransform) / sizeof(float), 0);
	const CD3DX12_ROOT_SIGNATURE_DESC root(2, parameters);
	winrt::com_ptr<ID3DBlob> serialized, errors;
	DX::ThrowIfFailed(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
	DX::ThrowIfFailed(d3d12Device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(nativeFGUIRoot.put())));

	const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	DX::ThrowIfFailed(d3d12Device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(nativeFGUIHeap.put())));
	D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
	view.Format = support.Format;
	view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	d3d12Device->CreateUnorderedAccessView(ui, nullptr, &view, nativeFGUIHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
	pipeline.pRootSignature = nativeFGUIRoot.get();
	pipeline.CS = { cs.data(), cs.size() };
	DX::ThrowIfFailed(d3d12Device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(nativeFGUIPipeline.put())));
}

void DX12SwapChain::EncodeNativeFrameGenerationUI(ID3D12GraphicsCommandList* commands, const HDRTransform& transform)
{
	auto* ui = uiBufferWrapped->resource.get();
	const auto desc = ui->GetDesc();
	D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(ui, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	commands->ResourceBarrier(1, &barrier);
	ID3D12DescriptorHeap* heaps[] = { nativeFGUIHeap.get() };
	commands->SetDescriptorHeaps(1, heaps);
	commands->SetComputeRootSignature(nativeFGUIRoot.get());
	commands->SetComputeRootDescriptorTable(0, nativeFGUIHeap->GetGPUDescriptorHandleForHeapStart());
	commands->SetComputeRoot32BitConstants(1, sizeof(HDRTransform) / sizeof(float), &transform, 0);
	commands->SetPipelineState(nativeFGUIPipeline.get());
	commands->Dispatch((UINT(desc.Width) + 7u) / 8u, (desc.Height + 7u) / 8u, 1);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	commands->ResourceBarrier(1, &barrier);
}

void DX12SwapChain::CreateNativeUIComposition(DXGI_FORMAT format)
{
	nativeUiPipeline = nullptr;
	nativeMenuPipeline = nullptr;
	nativeMenuUISeparate.reset();
	pendingHDRMenu.reset();
	nativeHDRHeap = nullptr;
	nativeHDRPipeline = nullptr;
	nativeFGUIPipeline = nullptr;
	nativeFGUIHeap = nullptr;
	nativeFGUIRoot = nullptr;
	nativeLastWorld = nullptr;
	lastWorldGeneration = 0;
	nativeScenePipeline = nullptr;
	nativeUiRoot = nullptr;
	nativeUiSrvHeap = nullptr;
	nativeUiRtvHeap = nullptr;
	nativeSceneSrvHeap = nullptr;
	try {
		constexpr uint64_t kMaxShaderBytes = 4 * 1024 * 1024;
		const auto directory = Util::PathHelpers::GetShadersPath() / "DX12NativeScene";
		const auto vs = Util::FileHelpers::ReadBoundedBinary(directory / "NativeUIVS.dxil", kMaxShaderBytes);
		const auto ps = Util::FileHelpers::ReadBoundedBinary(directory / "NativeUIPS.dxil", kMaxShaderBytes);
		CD3DX12_DESCRIPTOR_RANGE range;
		range.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0);
		CD3DX12_ROOT_PARAMETER parameters[2];
		parameters[0].InitAsDescriptorTable(1, &range, D3D12_SHADER_VISIBILITY_PIXEL);
		parameters[1].InitAsConstants(sizeof(HDRTransform) / sizeof(float), 0, 0, D3D12_SHADER_VISIBILITY_PIXEL);
		const CD3DX12_ROOT_SIGNATURE_DESC root(2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		DX::ThrowIfFailed(d3d12Device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(nativeUiRoot.put())));

		D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
		pipeline.pRootSignature = nativeUiRoot.get();
		pipeline.VS = { vs.data(), vs.size() };
		pipeline.PS = { ps.data(), ps.size() };
		pipeline.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
		auto& blend = pipeline.BlendState.RenderTarget[0];
		blend.BlendEnable = TRUE;
		blend.SrcBlend = D3D12_BLEND_ONE;
		blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
		blend.SrcBlendAlpha = D3D12_BLEND_ONE;
		blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
		pipeline.SampleMask = UINT_MAX;
		pipeline.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
		pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pipeline.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
		pipeline.DepthStencilState.DepthEnable = FALSE;
		pipeline.DepthStencilState.StencilEnable = FALSE;
		pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pipeline.NumRenderTargets = 1;
		pipeline.RTVFormats[0] = format;
		pipeline.SampleDesc.Count = 1;
		DX::ThrowIfFailed(d3d12Device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(nativeUiPipeline.put())));

		const D3D12_DESCRIPTOR_HEAP_DESC srvHeap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		const D3D12_DESCRIPTOR_HEAP_DESC rtvHeap{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kMaxBackBuffers, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		DX::ThrowIfFailed(d3d12Device->CreateDescriptorHeap(&srvHeap, IID_PPV_ARGS(nativeUiSrvHeap.put())));
		DX::ThrowIfFailed(d3d12Device->CreateDescriptorHeap(&rtvHeap, IID_PPV_ARGS(nativeUiRtvHeap.put())));
		D3D12_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Texture2D.MipLevels = 1;
		d3d12Device->CreateShaderResourceView(uiBufferWrapped->resource.get(), &view, nativeUiSrvHeap->GetCPUDescriptorHandleForHeapStart());
		const auto step = d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		view.Format = format;
		d3d12Device->CreateShaderResourceView(swapChainBufferWrapped->resource.get(), &view,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(nativeUiSrvHeap->GetCPUDescriptorHandleForHeapStart(), 1, step));
		const auto scenePS = Util::FileHelpers::ReadBoundedBinary(directory / "NativeScenePS.dxil", kMaxShaderBytes);
		pipeline.PS = { scenePS.data(), scenePS.size() };
		pipeline.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
		DX::ThrowIfFailed(d3d12Device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(nativeScenePipeline.put())));
		const D3D12_DESCRIPTOR_HEAP_DESC sceneHeap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMaxBackBuffers * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		DX::ThrowIfFailed(d3d12Device->CreateDescriptorHeap(&sceneHeap, IID_PPV_ARGS(nativeSceneSrvHeap.put())));
		for (UINT i = 0; i < kMaxBackBuffers; ++i)
			d3d12Device->CreateShaderResourceView(nullptr, &view,
				CD3DX12_CPU_DESCRIPTOR_HANDLE(nativeSceneSrvHeap->GetCPUDescriptorHandleForHeapStart(), INT(i * 2 + 1), step));

		// Optional paths fail independently of native world presentation.
		try {
			const auto menuPS = Util::FileHelpers::ReadBoundedBinary(directory / "NativeMenuPS.dxil", kMaxShaderBytes);
			pipeline.PS = { menuPS.data(), menuPS.size() };
			DX::ThrowIfFailed(d3d12Device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(nativeMenuPipeline.put())));
		} catch (const std::exception& e) {
			logger::warn("[DX12SwapChain] Using menu copy fallback: {}", e.what());
		}
		if (format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
			try {
				const auto hdrPS = Util::FileHelpers::ReadBoundedBinary(directory / "NativeHDRPS.dxil", kMaxShaderBytes);
				pipeline.PS = { hdrPS.data(), hdrPS.size() };
				DX::ThrowIfFailed(d3d12Device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(nativeHDRPipeline.put())));
				// Separate pairs for scene encoding and compositing over cached PQ.
				const D3D12_DESCRIPTOR_HEAP_DESC hdrHeap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMaxBackBuffers * 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
				DX::ThrowIfFailed(d3d12Device->CreateDescriptorHeap(&hdrHeap, IID_PPV_ARGS(nativeHDRHeap.put())));
			} catch (const std::exception& e) {
				nativeHDRPipeline = nullptr;
				nativeHDRHeap = nullptr;
				logger::warn("[DX12SwapChain] Native HDR unavailable: {}", e.what());
			}
			if (nativeHDRPipeline) {
				try {
					CreateNativeFrameGenerationUI();
				} catch (const std::exception& e) {
					nativeFGUIPipeline = nullptr;
					nativeFGUIHeap = nullptr;
					nativeFGUIRoot = nullptr;
					logger::warn("[DX12SwapChain] Falling back to D3D11 HDR UI conversion: {}", e.what());
				}
			}
		}
		const auto color = swapChainBufferWrapped->resource->GetDesc();
		const auto history = CD3DX12_RESOURCE_DESC::Tex2D(format, color.Width, color.Height, 1, 1);
		const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
		if (FAILED(d3d12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &history, D3D12_RESOURCE_STATE_COPY_DEST,
				nullptr, IID_PPV_ARGS(nativeLastWorld.put()))))
			logger::warn("[DX12SwapChain] Continuity image unavailable");
	} catch (const std::exception& e) {
		logger::error("[DX12SwapChain] Native presentation initialization failed; retaining compatibility rendering: {}", e.what());
		nativeScenePipeline = nullptr;
		nativeSceneSrvHeap = nullptr;
		nativeUiPipeline = nullptr;
		nativeUiRoot = nullptr;
		nativeUiSrvHeap = nullptr;
		nativeUiRtvHeap = nullptr;
	}
}

void DX12SwapChain::CompositeNativeUI(ID3D12GraphicsCommandList* commands, ID3D12Resource* target, bool menu)
{
	auto* ui = uiBufferWrapped->resource.get();
	const auto rtv = CD3DX12_CPU_DESCRIPTOR_HANDLE(nativeUiRtvHeap->GetCPUDescriptorHandleForHeapStart(),
		INT(frameIndex), d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV));
	d3d12Device->CreateRenderTargetView(target, nullptr, rtv);
	const D3D12_RESOURCE_BARRIER before[]{
		CD3DX12_RESOURCE_BARRIER::Transition(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET),
		CD3DX12_RESOURCE_BARRIER::Transition(ui, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
	};
	commands->ResourceBarrier(UINT(std::size(before)), before);
	if (menu) {
		const auto readMenu = CD3DX12_RESOURCE_BARRIER::Transition(swapChainBufferWrapped->resource.get(),
			D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		commands->ResourceBarrier(1, &readMenu);
	}
	DrawNativeFullscreen(commands, menu ? nativeMenuPipeline.get() : nativeUiPipeline.get(), nativeUiSrvHeap.get(),
		nativeUiSrvHeap->GetGPUDescriptorHandleForHeapStart(), rtv);
	if (menu) {
		const auto releaseMenu = CD3DX12_RESOURCE_BARRIER::Transition(swapChainBufferWrapped->resource.get(),
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		commands->ResourceBarrier(1, &releaseMenu);
	}
	const D3D12_RESOURCE_BARRIER after[]{
		CD3DX12_RESOURCE_BARRIER::Transition(ui, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
		CD3DX12_RESOURCE_BARRIER::Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST)
	};
	commands->ResourceBarrier(UINT(std::size(after)), after);
}

void DX12SwapChain::BeginNativeSceneFrame(uint32_t frame)
{
	if (!HasNativeScenePresentation())
		return;
	const auto revision = State::NativePreviewRevision();
	if (!pendingNativeScene || pendingNativeScene->frame != frame || pendingNativeScene->previewRevision != revision)
		pendingNativeScene = NativeSceneImage{ .frame = frame, .previewRevision = revision };
}

void DX12SwapChain::CancelNativeSceneFrame()
{
	pendingNativeScene.reset();
	lastWorldGeneration = 0;
}

void DX12SwapChain::SetNativeWorldContext(uint32_t frame, uint64_t generation, uint32_t cell)
{
	if (!IsNativeSceneFramePending(frame))
		return;
	pendingNativeScene->generation = generation;
	pendingNativeScene->cell = cell;
}

bool DX12SwapChain::CanReplayWorld(const NativeSceneImage& image) const
{
	// This is an independent display copy. Missing several producer frames
	// invalidates temporal history, but does not invalidate this world's color.
	const uint32_t age = image.frame - lastWorldFrame;
	return nativeLastWorld && image.generation && image.generation == lastWorldGeneration &&
		image.previewRevision == lastWorldPreviewRevision && image.cell && image.cell == lastWorldCell &&
		age < 0x80000000u;
}

bool DX12SwapChain::NativeWorldHistoryInterrupted() const
{
	if (!pendingNativeScene || !pendingNativeScene->generation || !nativeLastWorld || !pendingNativeScene->cell)
		return false;
	return worldReplays != 0 || !CanReplayWorld(*pendingNativeScene) || pendingNativeScene->frame - lastWorldFrame != 1u;
}

bool DX12SwapChain::IsNativeSceneFramePending(uint32_t frame) const
{
	return pendingNativeScene && pendingNativeScene->frame == frame;
}

bool DX12SwapChain::PublishNativeScene(uint32_t frame, ID3D12Resource* color, ID3D12Fence* ready, uint64_t value,
	std::shared_ptr<const void> lease, bool validWorld)
{
	if (!IsNativeSceneFramePending(frame) || (pendingNativeScene->generation && !validWorld) || !color || !ready || !value || value == UINT64_MAX ||
		ready->GetCompletedValue() == UINT64_MAX)
		return false;
	winrt::com_ptr<ID3D12Device> owner, fenceOwner;
	if (FAILED(color->GetDevice(IID_PPV_ARGS(owner.put()))) ||
		FAILED(ready->GetDevice(IID_PPV_ARGS(fenceOwner.put()))) ||
		owner.get() != d3d12Device.get() || fenceOwner.get() != d3d12Device.get())
		return false;
	const auto desc = color->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !desc.Width || !desc.Height ||
		desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1 || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
		return false;
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ desc.Format };
	if (FAILED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
		!(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
		return false;
	auto& image = *pendingNativeScene;
	image.color.copy_from(color);
	image.ready.copy_from(ready);
	image.value = value;
	image.lease = std::move(lease);
	return true;
}

void DX12SwapChain::DrawNativeFullscreen(ID3D12GraphicsCommandList* commands, ID3D12PipelineState* pipeline,
	ID3D12DescriptorHeap* srvHeap, D3D12_GPU_DESCRIPTOR_HANDLE srv, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const HDRTransform* transform)
{
	ID3D12DescriptorHeap* heaps[]{ srvHeap };
	commands->SetDescriptorHeaps(UINT(std::size(heaps)), heaps);
	commands->SetGraphicsRootSignature(nativeUiRoot.get());
	commands->SetPipelineState(pipeline);
	commands->SetGraphicsRootDescriptorTable(0, srv);
	if (transform)
		commands->SetGraphicsRoot32BitConstants(1, sizeof(HDRTransform) / sizeof(float), transform, 0);
	const D3D12_VIEWPORT viewport{ 0, 0, float(swapChainDesc.Width), float(swapChainDesc.Height), 0, 1 };
	const D3D12_RECT rect{ 0, 0, LONG(swapChainDesc.Width), LONG(swapChainDesc.Height) };
	commands->RSSetViewports(1, &viewport);
	commands->RSSetScissorRects(1, &rect);
	commands->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
	commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	commands->DrawInstanced(3, 1, 0, 0);
}

bool DX12SwapChain::PublishNativeHDRMenu(ID3D12Resource* scene, const HDRTransform& transform)
{
	pendingHDRMenu.reset();
	if (!HasNativeHDRPresentation() || !scene || !globals::state || !nativeMenuUISeparate.value_or(false))
		return false;
	const auto desc = scene->GetDesc();
	winrt::com_ptr<ID3D12Device> owner;
	if (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || desc.Width != swapChainDesc.Width ||
		desc.Height != swapChainDesc.Height || desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1 ||
		(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
		FAILED(scene->GetDevice(IID_PPV_ARGS(owner.put()))) || owner.get() != d3d12Device.get())
		return false;

	auto& menu = pendingHDRMenu.emplace();
	menu.scene.copy_from(scene);
	menu.transform = transform;
	menu.frame = globals::state->frameCount;
	menu.previewRevision = State::NativePreviewRevision();
	return true;
}

void DX12SwapChain::CacheNativeWorld(ID3D12GraphicsCommandList* commands, ID3D12Resource* target, const NativeSceneImage& image)
{
	// Cache display-resolution color after FSR and before UI. Never pin a producer slot.
	const auto copy = CD3DX12_RESOURCE_BARRIER::Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
	commands->ResourceBarrier(1, &copy);
	commands->CopyResource(nativeLastWorld.get(), target);
	const auto finish = CD3DX12_RESOURCE_BARRIER::Transition(target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
	commands->ResourceBarrier(1, &finish);
	worldReplays = 0;
	lastWorldFrame = image.frame;
	lastWorldCell = image.cell;
	lastWorldGeneration = image.generation;
	lastWorldPreviewRevision = image.previewRevision;
}

void DX12SwapChain::DrawNativeHDR(ID3D12GraphicsCommandList* commands, ID3D12Resource* target,
	ID3D12Resource* scene, const HDRTransform& transform, const NativeSceneImage* cache)
{
	// The engine's FP16 menu color and Scaleform may be written again only after
	// the queue releases them to COMMON and the D3D11 interop wait has passed.
	const auto sceneState = transform.inputPQ > 0.f ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
	auto* ui = uiBufferWrapped->resource.get();
	const auto step = d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const INT offset = INT(frameIndex * 4 + (transform.inputPQ > 0.f ? 2 : 0));
	const auto cpu = nativeHDRHeap->GetCPUDescriptorHandleForHeapStart();
	const auto gpu = CD3DX12_GPU_DESCRIPTOR_HANDLE(nativeHDRHeap->GetGPUDescriptorHandleForHeapStart(), offset, step);
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	d3d12Device->CreateShaderResourceView(ui, &view, CD3DX12_CPU_DESCRIPTOR_HANDLE(cpu, offset, step));
	view.Format = scene ? scene->GetDesc().Format : DXGI_FORMAT_R16G16B16A16_FLOAT;
	d3d12Device->CreateShaderResourceView(scene, &view, CD3DX12_CPU_DESCRIPTOR_HANDLE(cpu, offset + 1, step));

	const auto rtv = CD3DX12_CPU_DESCRIPTOR_HANDLE(nativeUiRtvHeap->GetCPUDescriptorHandleForHeapStart(),
		INT(frameIndex), d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV));
	d3d12Device->CreateRenderTargetView(target, nullptr, rtv);
	D3D12_RESOURCE_BARRIER barriers[3]{
		CD3DX12_RESOURCE_BARRIER::Transition(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET),
		CD3DX12_RESOURCE_BARRIER::Transition(ui, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
	};
	const UINT count = scene ? 3u : 2u;
	if (scene)
		barriers[2] = CD3DX12_RESOURCE_BARRIER::Transition(scene, sceneState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	commands->ResourceBarrier(count, barriers);
	DrawNativeFullscreen(commands, nativeHDRPipeline.get(), nativeHDRHeap.get(), gpu, rtv, &transform);
	for (UINT i = 0; i < count; ++i)
		std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
	if (cache) {
		commands->ResourceBarrier(count - 1, barriers + 1);
		CacheNativeWorld(commands, target, *cache);
	} else {
		commands->ResourceBarrier(count, barriers);
	}
}

void DX12SwapChain::RecordNativeHDRWorld(ID3D12GraphicsCommandList* commands, ID3D12Resource* target,
	const NativeSceneImage& image, HDRTransform transform)
{
	auto& upscaling = globals::features::upscaling;
	if (image.color) {
		const bool cache = nativeLastWorld && image.generation && image.cell;
		const bool externalUI = upscaling.ShouldUseFrameGenerationThisFrame() && !upscaling.UsesDLSSGFrameGen();
		transform.skipUI = (cache || externalUI) ? 1.f : 0.f;
		DrawNativeHDR(commands, target, image.color.get(), transform, cache ? &image : nullptr);
		if (!cache)
			lastWorldGeneration = 0;
		if (!cache || externalUI)
			return;
	} else {
		upscaling.frameGenerationPrepared = false;
		if (!CanReplayWorld(image)) {
			lastWorldGeneration = 0;
			transform.blackBackground = 1.f;
			DrawNativeHDR(commands, target, nullptr, transform);
			return;
		}
		++worldReplays;
	}

	// Compose live UI over the HUD-free display image. The history never retains
	// Scaleform, even on a replay while the producer has no image available.
	transform.inputPQ = 1.f;
	transform.skipUI = 0.f;
	DrawNativeHDR(commands, target, nativeLastWorld.get(), transform);
}

void DX12SwapChain::RecordNativeScene(ID3D12GraphicsCommandList* commands, ID3D12Resource* target, const NativeSceneImage& image)
{
	const auto rtv = CD3DX12_CPU_DESCRIPTOR_HANDLE(nativeUiRtvHeap->GetCPUDescriptorHandleForHeapStart(),
		INT(frameIndex), d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV));
	d3d12Device->CreateRenderTargetView(target, nullptr, rtv);
	const auto begin = CD3DX12_RESOURCE_BARRIER::Transition(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
	commands->ResourceBarrier(1, &begin);
	if (image.color) {
		const auto step = d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const auto cpu = CD3DX12_CPU_DESCRIPTOR_HANDLE(nativeSceneSrvHeap->GetCPUDescriptorHandleForHeapStart(), INT(frameIndex * 2), step);
		const auto gpu = CD3DX12_GPU_DESCRIPTOR_HANDLE(nativeSceneSrvHeap->GetGPUDescriptorHandleForHeapStart(), INT(frameIndex * 2), step);
		D3D12_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = image.color->GetDesc().Format;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Texture2D.MipLevels = 1;
		d3d12Device->CreateShaderResourceView(image.color.get(), &view, cpu);
		const auto read = CD3DX12_RESOURCE_BARRIER::Transition(image.color.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		commands->ResourceBarrier(1, &read);
		DrawNativeFullscreen(commands, nativeScenePipeline.get(), nativeSceneSrvHeap.get(), gpu, rtv);
		const auto release = CD3DX12_RESOURCE_BARRIER::Transition(image.color.get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		commands->ResourceBarrier(1, &release);
		if (nativeLastWorld && image.generation && image.cell) {
			CacheNativeWorld(commands, target, image);
			return;
		}
		lastWorldGeneration = 0;
	} else if (CanReplayWorld(image)) {
		++worldReplays;
		// Previous color is for display only. Never feed it into FG, FSR or reconstruction.
		globals::features::upscaling.frameGenerationPrepared = false;
		const D3D12_RESOURCE_BARRIER copy[]{
			CD3DX12_RESOURCE_BARRIER::Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST),
			CD3DX12_RESOURCE_BARRIER::Transition(nativeLastWorld.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE)
		};
		commands->ResourceBarrier(UINT(std::size(copy)), copy);
		commands->CopyResource(target, nativeLastWorld.get());
		const auto finish = CD3DX12_RESOURCE_BARRIER::Transition(nativeLastWorld.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
		commands->ResourceBarrier(1, &finish);
		return;
	} else {
		lastWorldGeneration = 0;
		// Missing or stale world data must never expose baseline raster color.
		globals::features::upscaling.frameGenerationPrepared = false;
		constexpr float unavailable[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
		commands->ClearRenderTargetView(rtv, unavailable, 0, nullptr);
	}
	const auto end = CD3DX12_RESOURCE_BARRIER::Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
	commands->ResourceBarrier(1, &end);
}

DXGISwapChainProxy* DX12SwapChain::GetSwapChainProxy()
{
	return swapChainProxy;
}

void DX12SwapChain::SetD3D11Device(ID3D11Device* a_d3d11Device)
{
	DX::ThrowIfFailed(a_d3d11Device->QueryInterface(IID_PPV_ARGS(&d3d11Device)));
}

void DX12SwapChain::SetD3D11DeviceContext(ID3D11DeviceContext* a_d3d11Context)
{
	DX::ThrowIfFailed(a_d3d11Context->QueryInterface(IID_PPV_ARGS(&d3d11Context)));
}

HRESULT DX12SwapChain::GetBuffer(UINT buffer, REFIID riid, void** ppSurface)
{
	if (!ppSurface)
		return E_POINTER;

	*ppSurface = nullptr;
	if (buffer != 0 || !swapChainBufferWrapped || !swapChainBufferWrapped->resource11)
		return DXGI_ERROR_INVALID_CALL;

	// IDXGISwapChain::GetBuffer returns an owned COM reference. Returning the raw
	// pointer here let the caller's Release destroy the shared texture while the
	// D3D12 side still retained and submitted its corresponding resource.
	return swapChainBufferWrapped->resource11->QueryInterface(riid, ppSurface);
}

HRESULT DX12SwapChain::ResizeBuffers(UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
	if (!swapChain)
		return DXGI_ERROR_INVALID_CALL;

	// DXGI defines zero as "preserve the current buffer count". FidelityFX's
	// frame-generation swap-chain stores the supplied value verbatim and uses it
	// as its replacement-buffer count, so forwarding zero leaves it with no valid
	// source resource at the next Present.
	const UINT effectiveBufferCount = bufferCount ? bufferCount : swapChainDesc.BufferCount;
	if (!bufferCount)
		logger::warn("[FidelityFX] Normalized ResizeBuffers count from 0 to {} to preserve replacement buffers", effectiveBufferCount);
	if (effectiveBufferCount != backBufferCount) {
		logger::error("[DX12SwapChain] Rejected unsupported resize buffer count change {} -> {}", backBufferCount, effectiveBufferCount);
		return DXGI_ERROR_UNSUPPORTED;
	}

	// Streamline uses the resize arguments verbatim when allocating its proxy textures.
	if (useDLSSG && (!width || !height)) {
		HWND hwnd{};
		const HRESULT hr = swapChain->GetHwnd(&hwnd);
		if (FAILED(hr))
			return hr;
		RECT client{};
		if (!GetClientRect(hwnd, &client))
			return HRESULT_FROM_WIN32(GetLastError());
		if (!width)
			width = static_cast<UINT>(std::max(1L, client.right));
		if (!height)
			height = static_cast<UINT>(std::max(1L, client.bottom));
	}

	if (HasNativeUIComposition()) {
		// Resize may replace the UI SRV and RTV heaps; retire both API timelines first.
		const auto uiDone = interopFence.Next();
		DX::ThrowIfFailed(d3d11Context->Signal(interopFence.fence11.get(), uiDone));
		d3d11Context->Flush();
		DX::ThrowIfFailed(commandQueue->Wait(interopFence.fence12.get(), uiDone));
		const auto presentDone = interopFence.Next();
		DX::ThrowIfFailed(commandQueue->Signal(interopFence.fence12.get(), presentDone));
		if (!interopFence.CpuWait(presentDone, kFrameFenceTimeoutMs))
			return DXGI_ERROR_WAS_STILL_DRAWING;
		CancelNativeSceneFrame();
		for (auto& image : inFlightNativeScenes)
			image.reset();
		pendingHDRMenu.reset();
		for (auto& menu : inFlightHDRMenus)
			menu.reset();
	}

	// These references are to FidelityFX replacement buffers. They must not keep
	// the old generation alive across the provider's resize, and must be refreshed
	// before CS records another copy.
	for (UINT i = 0; i < backBufferCount; i++) {
		swapChainBuffers[i] = nullptr;
	}
	const HRESULT result = swapChain->ResizeBuffers(effectiveBufferCount, width, height, format, flags);
	if (FAILED(result)) {
		// The resize didn't take effect, so the pre-resize buffers should still be
		// valid (unless the device itself is gone, in which case this also fails
		// and Present's null guard below is the last line of defense).
		for (UINT i = 0; i < backBufferCount; i++) {
			swapChain->GetBuffer(i, IID_PPV_ARGS(swapChainBuffers[i].put()));
		}
		return result;
	}

	DXGI_SWAP_CHAIN_DESC1 resizedDesc{};
	const HRESULT descResult = swapChain->GetDesc1(&resizedDesc);
	if (FAILED(descResult)) {
		// The resize itself succeeded; only the desc query failed. Re-fetch the
		// (already resized) buffers so Present isn't left with nulls.
		for (UINT i = 0; i < backBufferCount; i++) {
			swapChain->GetBuffer(i, IID_PPV_ARGS(swapChainBuffers[i].put()));
		}
		return descResult;
	}

	const bool wrappedResourcesChanged = resizedDesc.Width != swapChainDesc.Width ||
	                                     resizedDesc.Height != swapChainDesc.Height ||
	                                     resizedDesc.Format != swapChainDesc.Format;
	if (wrappedResourcesChanged)
		RecreateWrappedResources(resizedDesc);
	swapChainDesc = resizedDesc;
	auto& hdr = globals::features::hdrDisplay;
	if (wrappedResourcesChanged && hdr.loaded && HasNativeScenePresentation() && !HasNativeHDRPresentation()) {
		std::scoped_lock lock(hdr.settingsMutex);
		hdr.HoldHDROffWithoutHDRSwapChain();
		SetColorSpace(false);
	}

	for (UINT i = 0; i < backBufferCount; i++) {
		DX::ThrowIfFailed(swapChain->GetBuffer(i, IID_PPV_ARGS(swapChainBuffers[i].put())));
	}
	frameIndex = swapChain->GetCurrentBackBufferIndex();
	return S_OK;
}

template <bool WithAntiLag2>
HRESULT DX12SwapChain::PresentImpl(UINT SyncInterval, UINT Flags)
{
	auto& upscaling = globals::features::upscaling;
	auto* ui = globals::game::ui;
	const bool presenting = !(Flags & DXGI_PRESENT_TEST);
	if (!presenting && globals::features::dx12Control.GetActiveMode() == DX12Native::RendererMode::FullNative)
		return swapChain->Present(SyncInterval, Flags);
	ZoneNamedN(presentZone, "DX12SwapChain::PresentImpl", true);
	const bool worldRendered = globals::state->worldRenderedThisFrame;
	const bool loadingScreen = presenting && !worldRendered && ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
	if (pendingHDRMenu && pendingHDRMenu->frame != globals::state->frameCount)
		pendingHDRMenu.reset();
	// Some world frames bypass Main_PostProcessing. Never sample the
	// suppressed DX11 world or reuse a previous frame's generation guides.
	if (presenting && !loadingScreen && globals::game::graphicsState && !pendingHDRMenu && (worldRendered || lastWorldGeneration) &&
		upscaling.UseNativeWorldPresentation()) {
		const auto frame = globals::game::graphicsState->GetFrameCount();
		if (!IsNativeSceneFramePending(frame)) {
			BeginNativeSceneFrame(frame);
			globals::features::dx12Control.BindNativeWorldContext(frame);
			upscaling.frameGenerationPrepared = false;
		}
	}
	if (presenting && lastPresentWasLoadingScreen && worldRendered && ui) {
		const auto fader = ui->GetMenu<RE::FaderMenu>();
		if (fader && fader->GetRuntimeData().isActive) {
			lastWorldGeneration = 0;
			// The outgoing world can reach the proxy before the first black fade is drawn.
			constexpr float black[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
			d3d11Context->ClearRenderTargetView(swapChainBufferWrapped->rtv, black);
			if (pendingHDRMenu)
				pendingHDRMenu->transform.blackBackground = 1.f;
			if (pendingNativeScene)
				pendingNativeScene = NativeSceneImage{ .frame = pendingNativeScene->frame, .previewRevision = pendingNativeScene->previewRevision };
			upscaling.frameGenerationPrepared = false;
		}
	}

	// Do not convert Scaleform to the FG UI transfer function when this frame
	// will display a replay or a compatibility view with a live overlay.
	if ((globals::features::dx12Control.GetExecutionPolicy().fullNative && HasNativeScenePresentation() && !pendingNativeScene) || pendingHDRMenu ||
		(pendingNativeScene && (!pendingNativeScene->color || !globals::game::graphicsState ||
			pendingNativeScene->frame != globals::game::graphicsState->GetFrameCount() ||
			pendingNativeScene->previewRevision != State::NativePreviewRevision() ||
			(!useDLSSG && !upscaling.fidelityFX.MatchesNativeFrameGeneration(pendingNativeScene->frame, pendingNativeScene->generation)))))
		upscaling.frameGenerationPrepared = false;

	auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
	const bool isHDR = hdr && hdr->settings.enableHDR;
	const bool nativeHDR = isHDR && HasNativeHDRPresentation();
	const bool nativeFGUI = nativeHDR && nativeFGUIPipeline && !useDLSSG && !upscaling.UsesDLSSGFrameGen() &&
		pendingNativeScene && pendingNativeScene->color && upscaling.ShouldUseFrameGenerationThisFrame();
	// The fallback must finish before the shared D3D11 signal. On the native
	// path, leave Scaleform in gamma until the final world lease is accepted.
	if (hdr && !nativeFGUI)
		hdr->ScaleUIBrightnessForFG();

	globals::features::screenshotFeature.ProcessCaptureRequest();

	HDRTransform worldTransform;
	if (nativeHDR) {
		worldTransform.paperWhite = static_cast<float>(hdr->settings.hdrPaperWhite);
		worldTransform.peakNits = static_cast<float>(hdr->settings.hdrPeakNits);
		worldTransform.uiBrightness = hdr->settings.hdrUIBrightness;
		if (lastWorldPaperWhite != worldTransform.paperWhite) {
			lastWorldGeneration = 0;
			lastWorldPaperWhite = worldTransform.paperWhite;
		}
	}
	if (isHDR != lastWorldHDR) {
		lastWorldGeneration = 0;
		lastWorldHDR = isHDR;
	}

	// DXR and any upscaler for this frame have already been submitted. Let
	// them overlap the prior present, but don't queue two real presents in
	// a burst and then stall for both on back-buffer reuse.
	const bool paceWorld = presenting && pendingNativeScene && !pendingHDRMenu && !useDLSSG &&
		!(Flags & DXGI_PRESENT_DO_NOT_WAIT) && upscaling.UseNativeWorldPresentation();
	const auto reuseFence = frameFenceValues[frameIndex];
	const auto waitFence = paceWorld ?
		*std::max_element(std::begin(frameFenceValues), std::end(frameFenceValues)) : reuseFence;

	// Make the UI signal visible to the DX12 queue before any CPU wait.
	const uint64_t d3d11SignalValue = interopFence.Next();
	DX::ThrowIfFailed(d3d11Context->Signal(interopFence.fence11.get(), d3d11SignalValue));
	if (paceWorld)
		d3d11Context->Flush();
	DX::ThrowIfFailed(commandQueue->Wait(interopFence.fence12.get(), d3d11SignalValue));

	if (waitFence) {
		ZoneScopedN("DX12SwapChain::WaitForBackBuffer");
		DWORD waitError = 0;
#ifdef TRACY_ENABLE
		const auto waitStart = std::chrono::steady_clock::now();
#endif
		auto outcome = interopFence.CpuWaitOutcome(waitFence, kFrameFenceTimeoutMs, &waitError);
#ifdef TRACY_ENABLE
		TracyPlot("DX12.Present.WaitMs", (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count()));
		TracyPlot("DX12.Present.PacingFence", int64_t(waitFence != reuseFence));
#endif
		// An optional pacing deadline may expire. Only the allocator's
		// own fence is mandatory for recording into this back buffer.
		if (outcome == SharedFence::WaitOutcome::kTimeout && waitFence != reuseFence) {
			const auto completed = interopFence.fence12->GetCompletedValue();
			if (completed == UINT64_MAX)
				return DXGI_ERROR_DEVICE_REMOVED;
			if (completed >= reuseFence)
				outcome = SharedFence::WaitOutcome::kComplete;
		}
		TracyPlot("DX12.Present.BackBufferTimeout", int64_t(outcome == SharedFence::WaitOutcome::kTimeout));
		if (outcome == SharedFence::WaitOutcome::kTimeout) {
			static bool timeoutLogged = false;
			if (!std::exchange(timeoutLogged, true))
				logger::warn("[DX12SwapChain] frame fence did not retire within {} ms; skipping presents until it does", kFrameFenceTimeoutMs);
			return DXGI_ERROR_WAS_STILL_DRAWING;
		}
		if (outcome == SharedFence::WaitOutcome::kFailed)
			return waitError ? HRESULT_FROM_WIN32(waitError) : DXGI_ERROR_DEVICE_REMOVED;
	}
	// The prior slot's scene lease and descriptor can be reused only after its present fence.
	inFlightNativeScenes[frameIndex].reset();
	auto& hdrMenu = inFlightHDRMenus[frameIndex];
	hdrMenu = std::exchange(pendingHDRMenu, std::nullopt);
	if (hdrMenu && hdrMenu->previewRevision != State::NativePreviewRevision())
		hdrMenu->transform.blackBackground = 1.f;
	// A menu may open after pre-upscale. An already captured movie/menu owns
	// this present, including a close event between the UI draw and presentation.
	const bool menu = HasNativeScenePresentation() && (hdrMenu || upscaling.IsNativeCompatibilityView());
	// HDR output and its fallback already contain menu UI. If HDR was requested
	// but its resources are unavailable, the UI redirect can still be separate.
	const bool overlaySeparate = menu ? nativeMenuUISeparate.value_or(!isHDR) : !isHDR;
	const bool hdrMenuComposite = menu && overlaySeparate && nativeHDR;
	const bool nativeMenu = menu && overlaySeparate && (hdrMenuComposite || nativeMenuPipeline);
	const bool nativeScene = HasNativeScenePresentation() && pendingNativeScene.has_value() && !menu;
	if (nativeScene) {
		if (!globals::game::graphicsState || pendingNativeScene->frame != globals::game::graphicsState->GetFrameCount() ||
			pendingNativeScene->previewRevision != State::NativePreviewRevision()) {
			pendingNativeScene = NativeSceneImage{};
			upscaling.frameGenerationPrepared = false;
		}
		inFlightNativeScenes[frameIndex] = std::exchange(pendingNativeScene, std::nullopt);
		// Accept the color fence before configuring interpolation or choosing
		// who composites UI. Keep the producer lease through retirement.
		auto& image = *inFlightNativeScenes[frameIndex];
		if (!image.color || !image.ready || image.ready->GetCompletedValue() == UINT64_MAX ||
			FAILED(commandQueue->Wait(image.ready.get(), image.value))) {
			image.color = nullptr;
			upscaling.frameGenerationPrepared = false;
		}
	} else {
		CancelNativeSceneFrame();
		if (menu)
			upscaling.frameGenerationPrepared = false;
	}
#ifdef TRACY_ENABLE
	if (presenting && globals::features::dx12Control.GetActiveMode() == DX12Native::RendererMode::FullNative) {
		const auto& image = inFlightNativeScenes[frameIndex];
		TracyPlot("DX12.Present.WorldRendered", int64_t(worldRendered));
		TracyPlot("DX12.Present.SceneFrame", image && image->color ? int64_t(image->frame) : int64_t(-1));
		TracyPlot("DX12.Present.FGPrepared", int64_t(upscaling.frameGenerationPrepared));
	}
#endif
	DX::ThrowIfFailed(commandAllocators[frameIndex]->Reset());
	DX::ThrowIfFailed(commandLists[frameIndex]->Reset(commandAllocators[frameIndex].get(), nullptr));
	ReleaseRetiredDLSSGInputCopies();

	const auto prepareFidelityFX = [&](bool deferUI) {
		if constexpr (WithAntiLag2)
			PublishAntiLag2SwapChainData();
		ZoneScopedN("DX12SwapChain::FidelityFXPresent");
		upscaling.fidelityFX.Present(upscaling.ShouldUseFrameGenerationThisFrame(), isHDR, deferUI);
	};
	// Native FG preparation reads only the producer's depth/motion. Decide
	// whether it succeeded while the world can still receive the live HUD.
	const bool nativeFidelityFX = nativeScene && !useDLSSG;
	if (nativeFidelityFX) {
		prepareFidelityFX(nativeFGUI && upscaling.ShouldUseFrameGenerationThisFrame());
		if (!upscaling.fidelityFX.isFrameGenActive)
			upscaling.frameGenerationPrepared = false;
		TracyPlot("DX12.Present.FGActive", int64_t(upscaling.frameGenerationPrepared));
	}

	// Copy shared texture to swap chain buffer
	{
		auto fakeSwapChain = swapChainBufferWrapped->resource.get();
		auto realSwapChain = swapChainBuffers[frameIndex].get();
		// Null only after a resize failure severe enough that even the pre-resize
		// buffers couldn't be re-fetched (e.g. device removed) -- skip this frame's
		// copy/present rather than pass a null resource to D3D12.
		if (!realSwapChain)
			return DXGI_ERROR_DEVICE_REMOVED;
		const auto begin = CD3DX12_RESOURCE_BARRIER::Transition(realSwapChain, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
		commandLists[frameIndex]->ResourceBarrier(1, &begin);
		if (hdrMenuComposite) {
			// A late menu open can precede its first FP16 draw. Show live UI on
			// black instead of sampling a retained world or stale menu model.
			worldTransform.blackBackground = 1.f;
			DrawNativeHDR(commandLists[frameIndex].get(), realSwapChain,
				hdrMenu ? hdrMenu->scene.get() : nullptr, hdrMenu ? hdrMenu->transform : worldTransform);
		} else if (nativeMenu) {
			CompositeNativeUI(commandLists[frameIndex].get(), realSwapChain, true);
		} else if (nativeScene) {
			if (nativeHDR)
				RecordNativeHDRWorld(commandLists[frameIndex].get(), realSwapChain, *inFlightNativeScenes[frameIndex], worldTransform);
			else
				RecordNativeScene(commandLists[frameIndex].get(), realSwapChain, *inFlightNativeScenes[frameIndex]);
		} else {
			const auto read = CD3DX12_RESOURCE_BARRIER::Transition(fakeSwapChain, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
			commandLists[frameIndex]->ResourceBarrier(1, &read);
			commandLists[frameIndex]->CopyResource(realSwapChain, fakeSwapChain);
			const auto release = CD3DX12_RESOURCE_BARRIER::Transition(fakeSwapChain, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
			commandLists[frameIndex]->ResourceBarrier(1, &release);
		}
#ifdef TRACY_ENABLE
		if (nativeScene) {
			TracyPlot("DX12.Present.WorldReplays", int64_t(lastWorldGeneration ? worldReplays : 0u));
			TracyPlot("DX12.Present.WorldUnavailable", int64_t(!lastWorldGeneration && !inFlightNativeScenes[frameIndex]->color));
		}
#endif
		if (!nativeMenu && overlaySeparate && HasNativeUIComposition() && !upscaling.ShouldUseFrameGenerationThisFrame())
			CompositeNativeUI(commandLists[frameIndex].get(), realSwapChain);
		const auto finish = CD3DX12_RESOURCE_BARRIER::Transition(realSwapChain, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
		commandLists[frameIndex]->ResourceBarrier(1, &finish);
	}

	// A late menu, failed producer fence or replay needs the original gamma UI.
	const bool convertFGUI = nativeFGUI && nativeScene && upscaling.ShouldUseFrameGenerationThisFrame();
	if (convertFGUI) {
		worldTransform.tweenMenu = ui && ui->IsMenuOpen(RE::TweenMenu::MENU_NAME) ? 1.f : 0.f;
		EncodeNativeFrameGenerationUI(commandLists[frameIndex].get(), worldTransform);
	}

	if (useDLSSG) {
		auto& streamlineDX12 = upscaling.streamlineDX12;
		streamlineDX12.EnsureFrameToken();
		// The full per-frame PCL marker sequence is structural for interpolation
		// (eSimulationStart is emitted at the Reflex sleep site).
		streamlineDX12.EmitPCLMarker(sl::PCLMarker::eSimulationEnd);
		streamlineDX12.EmitPCLMarker(sl::PCLMarker::eRenderSubmitStart);
		// Skip tagging/interpolation without valid per-frame constants -- otherwise
		// DLSS-G interpolates against stale or default camera data.
		if (streamlineDX12.CheckFrameConstants(streamlineDX12.viewport)) {
			if (const auto inputs = CopyDLSSGInputs(commandLists[frameIndex].get())) {
				streamlineDX12.TagDX12Resources(commandLists[frameIndex].get(),
					(*inputs)[kDLSSGDepth], (*inputs)[kDLSSGMotionVectors], (*inputs)[kDLSSGHUDLessColor], (*inputs)[kDLSSGUIColorAndAlpha],
					swapChainDesc.Width, swapChainDesc.Height);
				streamlineDX12.ConfigureDLSSG(upscaling.ShouldUseFrameGenerationThisFrame());
			} else {
				streamlineDX12.ConfigureDLSSG(false);
			}
		} else {
			streamlineDX12.ConfigureDLSSG(false);
		}
	} else if (!nativeFidelityFX) {
		prepareFidelityFX(convertFGUI);
	}

	DX::ThrowIfFailed(commandLists[frameIndex]->Close());

	if (useDLSSG)
		upscaling.streamlineDX12.QueueWaitForDLSSGInputs(commandQueue.get());

	ID3D12CommandList* commandListsToExecute[] = { commandLists[frameIndex].get() };
	commandQueue->ExecuteCommandLists(1, commandListsToExecute);
	// The swap chain may enqueue a copy on registration. Submit PQ writes
	// first, leaving FG preparation on the original graphics command list.
	if (convertFGUI)
		upscaling.fidelityFX.RegisterFrameGenerationUI(upscaling.fidelityFX.isFrameGenActive);
	if (nativeScene || upscaling.fidelityFX.HasNativeFrameGenerationLease()) {
		// Release the producer slot as soon as the scene draw retires, not on
		// back-buffer reuse. Primary visibility slots may otherwise stay
		// leased while the next mandatory NC publication waits for a slot.
		const auto sceneDone = interopFence.Next();
		const HRESULT hr = commandQueue->Signal(interopFence.fence12.get(), sceneDone);
		frameFenceValues[frameIndex] = SUCCEEDED(hr) ? sceneDone : UINT64_MAX;
		if (nativeScene)
			DX12Native::RetireAfterFences(std::exchange(inFlightNativeScenes[frameIndex], std::nullopt), d3d12Device,
				{ DX12Native::FencePoint(interopFence.fence12.get(), frameFenceValues[frameIndex]) });
		upscaling.fidelityFX.RetireNativeFrameGeneration(interopFence.fence12.get(), frameFenceValues[frameIndex]);
		DX::ThrowIfFailed(hr);
	}
	if constexpr (WithAntiLag2)
		MarkAntiLag2EndOfFrame();

	if (useDLSSG) {
		upscaling.streamlineDX12.EmitPCLMarker(sl::PCLMarker::eRenderSubmitEnd);
		upscaling.streamlineDX12.EmitPCLMarker(sl::PCLMarker::ePresentStart);
	}

	{
		ZoneScopedN("DX12SwapChain::DXGIPresent");
		const HRESULT result = swapChain->Present(SyncInterval, Flags);
		TracyPlot("DX12.Present.Result", int64_t(result));
		DX::ThrowIfFailed(result);
	}
	if (presenting)
		lastPresentWasLoadingScreen = loadingScreen;

	if (useDLSSG) {
		upscaling.streamlineDX12.EmitPCLMarker(sl::PCLMarker::ePresentEnd);
		upscaling.streamlineDX12.TrackDLSSGInputFence();
	}

	// Wait for D3D12 to finish
	const uint64_t d3d12SignalValue = interopFence.Next();
	DX::ThrowIfFailed(commandQueue->Signal(interopFence.fence12.get(), d3d12SignalValue));
	frameFenceValues[frameIndex] = d3d12SignalValue;
	DX::ThrowIfFailed(d3d11Context->Wait(interopFence.fence11.get(), d3d12SignalValue));

	// Update the frame index
	frameIndex = swapChain->GetCurrentBackBufferIndex();

	ClearUIBuffer();

	// If VSync is disabled, use frame limiter to prevent tearing and optimise pacing
	if (SyncInterval == 0)
		upscaling.FrameLimiter();

	// Main_PostProcessing::thunk doesn't run on loading-screen frames, so its own
	// per-frame reset can't clear a stale true left over from the last gameplay
	// frame; reset here too so frame-gen doesn't interpolate through a transition.
	upscaling.frameGenerationPrepared = false;

	return S_OK;
}

HRESULT DX12SwapChain::Present(UINT SyncInterval, UINT Flags)
{
	return PresentImpl<false>(SyncInterval, Flags);
}

HRESULT DX12SwapChain::PresentWithAntiLag2(UINT SyncInterval, UINT Flags)
{
	return PresentImpl<true>(SyncInterval, Flags);
}

HRESULT DX12SwapChain::GetDevice(REFIID uuid, void** ppDevice)
{
	if (uuid == __uuidof(ID3D11Device) || uuid == __uuidof(ID3D11Device1) || uuid == __uuidof(ID3D11Device2) || uuid == __uuidof(ID3D11Device3) || uuid == __uuidof(ID3D11Device4) || uuid == __uuidof(ID3D11Device5)) {
		// COM out-pointers carry a reference the caller releases
		d3d11Device->AddRef();
		*ppDevice = d3d11Device.get();
		return S_OK;
	}

	return swapChain->GetDevice(uuid, ppDevice);
}

HANDLE DX12SwapChain::GetFrameLatencyWaitableObject()
{
	return swapChain->GetFrameLatencyWaitableObject();
}

DXGISwapChainProxy::DXGISwapChainProxy(IDXGISwapChain4* a_swapChain)
{
	swapChain = a_swapChain;
}

/****IUknown****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::QueryInterface(REFIID riid, void** ppvObj)
{
	if (!ppvObj)
		return E_POINTER;

	// The proxy only implements IDXGISwapChain; handing it out for IDXGISwapChain1+ would expose a short vtable
	*ppvObj = nullptr;
	if (riid != __uuidof(IUnknown) && riid != __uuidof(IDXGIObject) && riid != __uuidof(IDXGIDeviceSubObject) && riid != __uuidof(IDXGISwapChain))
		return E_NOINTERFACE;

	AddRef();
	*ppvObj = this;
	return S_OK;
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::AddRef()
{
	return swapChain->AddRef();
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::Release()
{
	return swapChain->Release();
}

/****IDXGIObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateData(_In_ REFGUID Name, UINT DataSize, _In_reads_bytes_(DataSize) const void* pData)
{
	return swapChain->SetPrivateData(Name, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateDataInterface(_In_ REFGUID Name, _In_opt_ const IUnknown* pUnknown)
{
	return swapChain->SetPrivateDataInterface(Name, pUnknown);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetPrivateData(_In_ REFGUID Name, _Inout_ UINT* pDataSize, _Out_writes_bytes_(*pDataSize) void* pData)
{
	return swapChain->GetPrivateData(Name, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetParent(_In_ REFIID riid, _COM_Outptr_ void** ppParent)
{
	return swapChain->GetParent(riid, ppParent);
}

/****IDXGIDeviceSubObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDevice(_In_ REFIID riid, _COM_Outptr_ void** ppDevice)
{
	return globals::features::upscaling.dx12SwapChain.GetDevice(riid, ppDevice);
}

/****IDXGISwapChain****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::Present(UINT SyncInterval, UINT Flags)
{
	return globals::features::upscaling.dx12SwapChain.Present(SyncInterval, Flags);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetBuffer(UINT buffer, _In_ REFIID riid, _COM_Outptr_ void** ppSurface)
{
	return globals::features::upscaling.dx12SwapChain.GetBuffer(buffer, riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetFullscreenState(BOOL Fullscreen, _In_opt_ IDXGIOutput* pTarget)
{
	return swapChain->SetFullscreenState(Fullscreen, pTarget);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFullscreenState(_Out_opt_ BOOL* pFullscreen, _COM_Outptr_opt_result_maybenull_ IDXGIOutput** ppTarget)
{
	return swapChain->GetFullscreenState(pFullscreen, ppTarget);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDesc(_Out_ DXGI_SWAP_CHAIN_DESC* pDesc)
{
	return swapChain->GetDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
	return globals::features::upscaling.dx12SwapChain.ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeTarget(_In_ const DXGI_MODE_DESC* pNewTargetParameters)
{
	return swapChain->ResizeTarget(pNewTargetParameters);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetContainingOutput(_COM_Outptr_ IDXGIOutput** ppOutput)
{
	return swapChain->GetContainingOutput(ppOutput);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFrameStatistics(_Out_ DXGI_FRAME_STATISTICS* pStats)
{
	return swapChain->GetFrameStatistics(pStats);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetLastPresentCount(_Out_ UINT* pLastPresentCount)
{
	return swapChain->GetLastPresentCount(pLastPresentCount);
}

void DX12SwapChain::SetColorSpace(bool enableHDR)
{
	if (!swapChain)
		return;

	if (enableHDR) {
		swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
		logger::info("[DX12SwapChain] Set color space to HDR10 (PQ/BT.2020)");
	} else {
		swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
		logger::info("[DX12SwapChain] Set color space to SDR (sRGB)");
	}
}

void DX12SwapChain::ClearUIBuffer()
{
	pendingHDRMenu.reset();
	nativeMenuUISeparate.reset();
	if (!uiBufferWrapped)
		return;

	CS_GPU_PASS("DX12SwapChain::ClearUIBuffer");
	const float clearColor[4]{};
	d3d11Context->ClearRenderTargetView(uiBufferWrapped->rtv, clearColor);
}

void DX12SwapChain::RetireDLSSGInputCopy(winrt::com_ptr<ID3D12Resource>& a_copy)
{
	if (!a_copy)
		return;
	const auto& streamline = globals::features::upscaling.streamlineDX12;
	retiredDLSSGInputCopies.push_back({ std::move(a_copy), *std::max_element(std::begin(frameFenceValues), std::end(frameFenceValues)),
		streamline.dlssgInputFence.GetFence(), streamline.dlssgInputFence.GetTarget(), streamline.dlssgInputTargetsTracked, streamline.dlssgInputTargetStale });
}

void DX12SwapChain::ReleaseRetiredDLSSGInputCopies()
{
	if (retiredDLSSGInputCopies.empty() || !interopFence.fence12)
		return;
	const uint64_t presentDone = interopFence.fence12->GetCompletedValue();
	const auto& streamline = globals::features::upscaling.streamlineDX12;
	auto* inputFence = streamline.dlssgInputFence.GetFence();
	const uint64_t dlssgDone = inputFence ? inputFence->GetCompletedValue() : 0;
	// Latch the first target tracked after a stale retirement; waiting on the newest one never ends while DLSS-G lags.
	for (auto& retired : retiredDLSSGInputCopies) {
		if (retired.dlssgTargetStale && inputFence && streamline.dlssgInputTargetsTracked > retired.dlssgTargetsTracked) {
			retired.dlssgFence = inputFence;
			retired.dlssgFenceValue = streamline.dlssgInputFence.GetTarget();
			retired.dlssgTargetStale = false;
		}
	}
	std::erase_if(retiredDLSSGInputCopies, [&](const RetiredDLSSGInputCopy& a_retired) {
		if (presentDone < a_retired.presentFenceValue)
			return false;
		if (!streamline.dlssgResourcesRetained)
			return true;
		if (!a_retired.dlssgFence || a_retired.dlssgFence != inputFence)
			return true;
		return dlssgDone >= a_retired.dlssgFenceValue;
	});
}

std::optional<std::array<ID3D12Resource*, DX12SwapChain::kDLSSGInputCount>> DX12SwapChain::CopyDLSSGInputs(ID3D12GraphicsCommandList* a_commandList)
{
	static constexpr const wchar_t* kCopyNames[kDLSSGInputCount] = {
		L"DX12SwapChain::DLSSGDepthCopy",
		L"DX12SwapChain::DLSSGMotionVectorCopy",
		L"DX12SwapChain::DLSSGHUDLessColorCopy",
		L"DX12SwapChain::DLSSGUIColorAndAlphaCopy",
	};
	const WrappedResource* sources[kDLSSGInputCount] = { depthBufferShared12, motionVectorBufferShared12, swapChainBufferWrapped, uiBufferWrapped };

	std::array<ID3D12Resource*, kDLSSGInputCount> copies{};
	std::array<D3D12_RESOURCE_BARRIER, kDLSSGInputCount * 2> toCopy{};
	std::array<D3D12_RESOURCE_BARRIER, kDLSSGInputCount * 2> toCommon{};
	uint32_t barrierCount = 0;
	for (uint32_t i = 0; i < kDLSSGInputCount; ++i) {
		auto* source = sources[i] ? sources[i]->resource.get() : nullptr;
		if (!source)
			continue;
		auto sourceDesc = source->GetDesc();
		auto& copy = dlssgInputCopies[i];
		if (copy) {
			const auto copyDesc = copy->GetDesc();
			if (copyDesc.Width != sourceDesc.Width || copyDesc.Height != sourceDesc.Height || copyDesc.Format != sourceDesc.Format)
				RetireDLSSGInputCopy(copy);
		}
		if (!copy) {
			sourceDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
			sourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			sourceDesc.Alignment = 0;
			const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
			if (FAILED(d3d12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &sourceDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(copy.put())))) {
				static bool errorLogged = false;
				if (!std::exchange(errorLogged, true))
					logger::error("[DX12SwapChain] Could not allocate a DLSS-G input copy; frame generation is skipped this frame");
				return std::nullopt;
			}
			copy->SetName(kCopyNames[i]);
		}
		copies[i] = copy.get();
		toCopy[barrierCount] = CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
		toCommon[barrierCount++] = CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
		toCopy[barrierCount] = CD3DX12_RESOURCE_BARRIER::Transition(copies[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
		toCommon[barrierCount++] = CD3DX12_RESOURCE_BARRIER::Transition(copies[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
	}
	if (!barrierCount)
		return copies;

	a_commandList->ResourceBarrier(barrierCount, toCopy.data());
	for (uint32_t i = 0; i < kDLSSGInputCount; ++i) {
		if (copies[i])
			a_commandList->CopyResource(copies[i], sources[i]->resource.get());
	}
	a_commandList->ResourceBarrier(barrierCount, toCommon.data());
	return copies;
}

DX12SwapChain::BlurResources DX12SwapChain::GetBlurResources() const
{
	BlurResources res;
	if (swapChainBufferWrapped) {
		res.backbufferTex = swapChainBufferWrapped->resource11;
		res.backbufferRTV = swapChainBufferWrapped->rtv;
		res.backbufferSRV = swapChainBufferWrapped->srv;
	}
	if (uiBufferWrapped) {
		res.uiBufferSRV = uiBufferWrapped->srv;
		res.uiBufferRTV = uiBufferWrapped->rtv;
	}
	return res;
}


void DX12SwapChain::CreateSharedResources()
{
	if (globals::features::dx12Control.GetActiveMode() == DX12Native::RendererMode::FullNative)
		return; // Full Native FG leases NC's depth and motion directly.
	auto renderer = globals::game::renderer;

	// Create depth buffer
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC texDesc{};
	main.texture->GetDesc(Util::AsW32(&texDesc));
	texDesc.Format = DXGI_FORMAT_R32_FLOAT;
	depthBufferShared12 = new WrappedResource(texDesc, d3d11Device.get(), d3d12Device.get(), "DX12SwapChain::DepthBufferShared");

	// Create motion vector buffer
	auto& motionVector = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
	motionVector.texture->GetDesc(Util::AsW32(&texDesc));
	motionVectorBufferShared12 = new WrappedResource(texDesc, d3d11Device.get(), d3d12Device.get(), "DX12SwapChain::MotionVectorBufferShared");
}

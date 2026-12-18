#include "ActiveClusteredLighting.h"

#include "Features/DX12/DX12Control.h"
#include "Features/LightLimitFix.h"
#include "Features/NativeLLF/NativeLightRenderer.h"
#include "Features/NativeLLF/NativeLightingFeature.h"
#include "Globals.h"

bool ClusteredLighting::IsActive()
{
	return globals::features::dx12Control.GetExecutionPolicy().rasterLightDelivery || globals::features::lightLimitFix.loaded;
}

ClusteredLighting::PerFrame ClusteredLighting::GetActiveFrameData()
{
	if (globals::features::dx12Control.GetExecutionPolicy().rasterLightDelivery)
		return NativeLLF::GetRenderer().GetCommonBufferData();
	if (globals::features::dx12Control.GetExecutionPolicy().fullNative)
		return {};
	return globals::features::lightLimitFix.GetCommonBufferData();
}

std::array<ID3D11ShaderResourceView*, 3> ClusteredLighting::GetActiveClusterViews()
{
	if (globals::features::dx12Control.GetExecutionPolicy().rasterLightDelivery)
		return NativeLLF::GetRenderer().GetClusterViews();
	if (globals::features::dx12Control.GetExecutionPolicy().fullNative)
		return {};
	return globals::features::lightLimitFix.GetClusterViews();
}

void ClusteredLighting::AppendShaderDefines(std::vector<std::pair<const char*, const char*>>& defines)
{
	if (IsActive())
		defines.emplace_back("LIGHT_LIMIT_FIX", "");
	if (globals::features::dx12Control.GetExecutionPolicy().rasterLightDelivery)
		defines.emplace_back("NATIVE_LLF", "1");
}

bool ClusteredLighting::BindActiveVolumeShadowResourcesCS()
{
	return !globals::features::dx12Control.UsesNativeLLF() && globals::features::lightLimitFix.loaded &&
	       globals::features::lightLimitFix.BindShadowResourcesCS();
}

bool ClusteredLighting::SunLitHairEnabled()
{
	if (globals::features::dx12Control.GetExecutionPolicy().rasterLightDelivery)
		return NativeLLF::GetRenderer().SunLitHairEnabled();
	return !globals::features::dx12Control.GetExecutionPolicy().fullNative && globals::features::lightLimitFix.settings.SunLitHair;
}

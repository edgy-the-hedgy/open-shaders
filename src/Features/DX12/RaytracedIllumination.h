#pragma once

#include <d3d11_4.h>
#include <memory>

struct GraphicsBackend;

namespace DX12Native
{
	struct TopLevel;
	struct CharacterCasterFrame;

	struct IlluminationInputs
	{
		ID3D11ShaderResourceView* main;
		ID3D11ShaderResourceView* normalGloss;
		ID3D11ShaderResourceView* reflectance;
		ID3D11ShaderResourceView* depth;
		ID3D11ShaderResourceView* albedo;
		ID3D11ShaderResourceView* motion;
		ID3D11ShaderResourceView* shadowVisibility = nullptr;
	};

	struct IlluminationOutputs
	{
		ID3D11ShaderResourceView* diffuse = nullptr;
		ID3D11ShaderResourceView* specular = nullptr;
		ID3D11ShaderResourceView* receivers = nullptr;
		ID3D11ShaderResourceView* water = nullptr;

		/** @brief Publish this frame's water result or explicitly unbind it. */
		void BindWater() const;
	};

	/** @brief Trace indirect light for the raster G-buffer using the existing shadow scene. */
	class IlluminationPass
	{
	public:
		~IlluminationPass();
		/** @brief Release the cache and retire in-flight work after a scene or shader reset. */
		void Reset();
		/** @brief Queue the opaque receiver snapshot and the DXR pass. */
		bool Submit(const GraphicsBackend&, const IlluminationInputs&, std::shared_ptr<const TopLevel>, std::shared_ptr<const CharacterCasterFrame>);
		/** @brief Order the deferred composite after the GPU writes without waiting on the CPU. */
		IlluminationOutputs Acquire();

	private:
		struct Resources;
		std::shared_ptr<Resources> resources;
		bool failed = false;
	};
}

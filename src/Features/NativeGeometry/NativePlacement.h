#pragma once

#include "NativePlacementPolicy.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/N/NiAVObject.h"
#include "RE/N/NiTimeController.h"
#include "RE/N/NiRTTI.h"
#include <string_view>

namespace NativeGeometry
{
	inline bool IsUnderRoot(const RE::NiAVObject* object, const RE::NiAVObject* root)
	{
		if (!root)
			return false;
		for (uint32_t depth = 0; object && depth < kSceneOwnerDepth; ++depth, object = object->parent)
			if (object == root)
				return true;
		return false;
	}

	/** Material/UV controllers do not move a rigid BLAS or its instance. */
	inline bool HasPlacementController(const RE::NiAVObject& object)
	{
		for (auto* controller = object.GetControllers(); controller; controller = controller->GetNext()) {
			const auto* rtti = controller->GetRTTI();
			const std::string_view name = rtti && rtti->GetName() ? rtti->GetName() : "";
			if (name == "NiUVController" || name == "NiTextureTransformController" ||
				name == "NiAlphaController" || name == "NiMaterialColorController" ||
				name == "BSLightingShaderPropertyFloatController" || name == "BSLightingShaderPropertyColorController" ||
				name == "BSEffectShaderPropertyFloatController" || name == "BSEffectShaderPropertyColorController")
				continue;
			return true;
		}
		return false;
	}

	inline Placement ClassifyPlacement(auto* reference)
	{
		if (!reference)
			return Placement::Unknown;
		if (reference->IsActor())
			return Placement::Actor;
		const auto* base = reference->GetBaseObject();
		if (!base)
			return Placement::Unknown;
		return !reference->IsDynamicForm() && !reference->HasVMAD() &&
			base->Is(RE::FormType::Static, RE::FormType::StaticCollection, RE::FormType::Furniture) ? Placement::Fixed : Placement::Live;
	}
}

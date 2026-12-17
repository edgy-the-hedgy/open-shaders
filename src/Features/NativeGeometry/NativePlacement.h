#pragma once

#include "NativePlacementPolicy.h"
#include "RE/T/TESObjectREFR.h"

namespace NativeGeometry
{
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
			base->Is(RE::FormType::Static, RE::FormType::StaticCollection) ? Placement::Fixed : Placement::Live;
	}
}

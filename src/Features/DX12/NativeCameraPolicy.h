#pragma once

#include "Features/NativeComposite/NativeCompositeTypes.h"

namespace DX12Native
{
	/** @brief History requires a contiguous engine frame and compatible scene/resource epoch. */
	constexpr bool CameraHistoryCompatible(NativeComposite::FrameIdentity previous, NativeComposite::FrameIdentity next,
		NativeComposite::Extent previousExtent, NativeComposite::Extent nextExtent, bool historyReset)
	{
		return !historyReset && previous.generation == next.generation &&
		       uint32_t(next.frame - previous.frame) == 1u && previousExtent.Valid() && previousExtent == nextExtent;
	}
}

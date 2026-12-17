#ifndef NATIVE_PARALLAX_STABILITY_HLSLI
#define NATIVE_PARALLAX_STABILITY_HLSLI

#ifdef __cplusplus
#define NATIVE_PARALLAX_FN inline constexpr
#else
#define NATIVE_PARALLAX_FN
#endif

namespace NativeParallax
{
    NATIVE_PARALLAX_FN float Unit(float x)
    {
        return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
    }

    NATIVE_PARALLAX_FN float Smooth(float a, float b, float x)
    {
        const float t = Unit((x - a) / (b - a));
        return t * t * (3.0f - 2.0f * t);
    }

    // Fade relief before grazing projections and minified heights become unstable.
    NATIVE_PARALLAX_FN float Strength(float facing, float mip)
    {
        return 0.35f * Smooth(0.10f, 0.45f, facing) * (1.0f - Smooth(2.0f, 5.0f, mip));
    }

    // Same silhouette flattening policy as the earlier Native Extended Materials path.
    NATIVE_PARALLAX_FN float Flatten(float facing, float bend)
    {
        return Unit(Unit(1.0f - 2.0f * facing) * Unit(bend) / (facing > 0.0625f ? facing : 0.0625f));
    }
}

#undef NATIVE_PARALLAX_FN
#endif

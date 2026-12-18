#pragma once

#include "../NativeRays/LightingInputs.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace NativeComposite
{
	// Appended directly after the 88-byte sprite prefix for strip entries only.
	struct StripQuad
	{
		std::array<float, 4> start, end;  // left.xy, right.xy, in pixels
		std::array<float, 4> depth, reciprocalW; // start left/right, end left/right
		std::array<float, 4> endColor;
	};
	static_assert(sizeof(StripQuad) == 80);

	template <class Emit>
	void ProjectStrip(const NativeRays::ParticleStrip& strip, const float (&matrix)[4][4],
		const std::array<float, 3>& origin, float width, float height, float scale, Emit&& emit)
	{
		struct Point
		{
			float x, y, z, w, radius, along;
			std::array<float, 4> color;
		};
		const auto clipPoint = [&](size_t i) {
			const auto& p = strip.points[i];
			const auto row = [&](size_t j) {
				float value = matrix[j][3];
				for (size_t k = 0; k < 3; ++k)
					value += matrix[j][k] * (p.positionRadius[k] - origin[k]);
				return value;
			};
			return Point{ row(0), row(1), row(2), row(3), p.positionRadius[3], p.along, p.color };
		};
		const auto project = [&](const Point& a, const Point& b, float t) {
			const float q = 1.f / std::lerp(a.w, b.w, t);
			Point p{ (0.5f + 0.5f * std::lerp(a.x, b.x, t) * q) * width,
				(0.5f - 0.5f * std::lerp(a.y, b.y, t) * q) * height,
				std::clamp(std::lerp(a.z, b.z, t) * q, 0.f, 1.f), q,
				std::lerp(a.radius, b.radius, t) * q * scale, std::lerp(a.along, b.along, t), {} };
			for (size_t k = 0; k < 4; ++k)
				p.color[k] = std::lerp(a.color[k], b.color[k], t);
			return p;
		};
		const auto normal = [](const Point& a, const Point& b) {
			const float dx = b.x - a.x, dy = b.y - a.y;
			const float length = std::sqrt(dx * dx + dy * dy);
			return length > 1e-4f ? std::array<float, 2>{ dy / length, -dx / length } : std::array<float, 2>{};
		};
		const auto edge = [](const Point& p, std::array<float, 2> a, std::array<float, 2> b) {
			// Share a cross-section at each knot. Limit miters at tight turns.
			const float factor = p.radius / std::max(0.5f, 1.f + a[0] * b[0] + a[1] * b[1]);
			const float x = (a[0] + b[0]) * factor, y = (a[1] + b[1]) * factor;
			return std::array<float, 4>{ p.x - x, p.y - y, p.x + x, p.y + y };
		};

		const auto crossSection = [&](size_t index, const Point& center, std::array<float, 4>& coords,
			std::array<float, 4>& depth, std::array<float, 4>& invW, size_t offset) {
			const auto& half = strip.points[index].halfEdge;
			if (half == std::array<float, 3>{})
				return;
			auto left = center, right = center;
			const auto axis = [&](size_t row) {
				return matrix[row][0] * half[0] + matrix[row][1] * half[1] + matrix[row][2] * half[2];
			};
			left.x -= axis(0); right.x += axis(0);
			left.y -= axis(1); right.y += axis(1);
			left.z -= axis(2); right.z += axis(2);
			left.w -= axis(3); right.w += axis(3);
			const auto inside = [](const Point& v) { return v.w > 0.001f && v.z >= 0.f && v.z <= v.w; };
			if (!inside(left) || !inside(right))
				return;
			auto l = project(left, left, 0.f), r = project(right, right, 0.f);
			const float dot = (r.x - l.x) * (coords[2] - coords[0]) + (r.y - l.y) * (coords[3] - coords[1]);
			if (!std::isfinite(dot) || std::abs(dot) < 1e-4f)
				return;
			if (dot < 0.f)
				std::swap(l, r);
			coords = { l.x, l.y, r.x, r.y };
			depth[offset] = l.z;
			depth[offset + 1] = r.z;
			invW[offset] = l.w;
			invW[offset + 1] = r.w;
		};

		for (size_t i = 1; i < strip.points.size(); ++i) {
			const auto a = clipPoint(i - 1), b = clipPoint(i);
			// Intersect the live segment with 0 <= z <= w before projection.
			// This handles forward and reversed depth, including camera crossings.
			float lo = 0.f, hi = 1.f;
			const auto plane = [&](float x, float y) {
				if (!std::isfinite(x) || !std::isfinite(y) || (x < 0.f && y < 0.f))
					return false;
				if (x < 0.f) lo = std::max(lo, x / (x - y));
				if (y < 0.f) hi = std::min(hi, x / (x - y));
				return lo < hi;
			};
			if (!plane(a.w - 0.001f, b.w - 0.001f) || !plane(a.z, b.z) || !plane(a.w - a.z, b.w - b.z))
				continue;
			const auto p = project(a, b, lo), q = project(a, b, hi);
			const auto side = normal(p, q);
			if ((side[0] == 0.f && side[1] == 0.f) || std::max(p.radius, q.radius) < 0.25f)
				continue;
			auto before = side, after = side;
			if (lo == 0.f && i > 1) {
				const auto previous = clipPoint(i - 2);
				if (previous.w > 0.001f)
					before = normal(project(previous, previous, 0.f), p);
			}
			if (hi == 1.f && i + 1 < strip.points.size()) {
				const auto next = clipPoint(i + 1);
				if (next.w > 0.001f)
					after = normal(q, project(next, next, 0.f));
			}
			StripQuad quad{ edge(p, before, side), edge(q, side, after),
				{ p.z, p.z, q.z, q.z }, { p.w, p.w, q.w, q.w }, q.color };
			if (lo == 0.f)
				crossSection(i - 1, a, quad.start, quad.depth, quad.reciprocalW, 0);
			if (hi == 1.f)
				crossSection(i, b, quad.end, quad.depth, quad.reciprocalW, 2);
			auto uv = strip.uvTransform;
			uv[3] += uv[1] * p.along;
			uv[1] *= q.along - p.along;
			emit(quad, p.color, uv, side);
		}
	}
}

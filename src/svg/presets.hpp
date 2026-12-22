#pragma once

#include "common.hpp"

#include <cstdio>
#include <limits>
#include <utility>

namespace vector::svg {

// One animation slot of the preset timeline.
struct Clip {
	std::string preset = "none";
	double duration = 1, delay = 0;
	std::string easing = "ease-out";
	bool on() const { return !preset.empty() && preset != "none"; }
};

// Intro -> looping emphasis -> outro, compiled to CSS keyframes for the animation engine.
// Intro/outro animate a wrapper group around the whole document; the loop animates an inner group
// (or elements matching loop_target), so the effects compose.
struct Timeline {
	Clip intro, loop, outro;
	std::string loop_target; // CSS selector, empty = whole image
	double loop_count = 0;   // 0 = infinite
	bool loop_alternate = false;
	double amount = 1; // effect intensity
	RGBA color1{255, 255, 255, 255}, color2{255, 0, 0, 255};
	double hold = 0;         // seconds after the intro before the outro starts by itself; 0 = manual
	bool hide_after = false; // hide the scene item(s) once the outro has finished

	bool active() const { return intro.on() || loop.on() || outro.on(); }
	bool draws() const { return intro.preset == "draw" || outro.preset == "draw"; }
	double margin = 0; // extra canvas around the content (fraction of size) so motion isn't clipped
	// Whether a preset draws outside the image bounds (grows, rotates or moves past the edges).
	bool overflows() const
	{
		auto in = [](const Clip &c) {
			return c.preset == "pop" || c.preset == "drop" || c.preset == "spin";
		};
		auto &l = loop.preset;
		return in(intro) || in(outro) || (loop.on() && l != "breathe" && l != "blink" && l != "color");
	}
	double intro_end() const { return intro.on() ? intro.delay + intro.duration : 0; }
};

// Editor keyframe track: one property of the elements matching a CSS selector. A key's easing shapes
// the segment that starts at it. Props: x, y (px), scale, rotate (deg), opacity, fill, stroke.
struct Key {
	double t = 0;
	std::string value, easing = "ease-in-out";
};
struct Track {
	std::string target, prop;
	std::vector<Key> keys;
};
// The editor layer: custom tracks that coexist with (and play alongside) the presets.
struct Keyframes {
	std::vector<Track> tracks;
	double length = 5;
	bool loop = false;
	bool active() const
	{
		for (auto &t : tracks)
			if (!t.keys.empty())
				return true;
		return false;
	}
};

struct Preset {
	const char *id, *label;
};
const std::vector<Preset> &entrance_presets();
const std::vector<Preset> &emphasis_presets();
const std::vector<Preset> &easings();
const std::vector<Preset> &track_props();

// Minimal "{}" formatter (std::format with floating point needs macOS 13.3+).
inline std::string sf_arg(double v)
{
	char b[32];
	snprintf(b, sizeof b, "%g", v);
	return b;
}
inline std::string sf_arg(const std::string &v)
{
	return v;
}
template<class... A> std::string sf(const char *f, const A &...a)
{
	std::string parts[] = {sf_arg(a)..., ""}, out = f;
	size_t pos = 0;
	for (auto &part : parts)
		if ((pos = out.find("{}", pos)) != std::string::npos) {
			out.replace(pos, 2, part);
			pos += part.size();
		}
	return out;
}

static constexpr double never = std::numeric_limits<double>::infinity();
static constexpr const char *fx_id = "__vector_fx", *root_id = "__vector_root";

// strokes: element id -> path length, for the "draw" preset.
std::string timeline_css(const Timeline &tl, double w, double h,
			 const std::vector<std::pair<std::string, double>> &strokes);

} // namespace vector::svg

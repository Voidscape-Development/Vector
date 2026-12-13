#pragma once

#include "common.hpp"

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
	double intro_end() const { return intro.on() ? intro.delay + intro.duration : 0; }
};

struct Preset {
	const char *id, *label;
};
const std::vector<Preset> &entrance_presets();
const std::vector<Preset> &emphasis_presets();
const std::vector<Preset> &easings();

static constexpr double never = std::numeric_limits<double>::infinity();
static constexpr const char *fx_id = "__vector_fx", *root_id = "__vector_root";

// strokes: element id -> path length, for the "draw" preset.
std::string timeline_css(const Timeline &tl, double w, double h,
			 const std::vector<std::pair<std::string, double>> &strokes);

} // namespace vector::svg

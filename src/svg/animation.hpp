#pragma once

#include <lunasvg.h>
#include <pugixml.hpp>

#include <memory>
#include <string>
#include <string_view>

namespace vector::svg {

// Drives SMIL (<animate>, <set>, <animateTransform>, <animateMotion>, <animateColor>) and
// CSS (@keyframes + animation*) animations on top of a lunasvg document.
class Animator {
public:
	Animator();
	~Animator();
	// Extracts animations from the DOM before it is handed to lunasvg. Mutates the DOM:
	// every element gets an id, animation elements and @keyframes blocks are removed.
	void collect(pugi::xml_node root);
	// Resolves targets/selectors against the parsed document and captures base values.
	void bind(lunasvg::Document &doc);
	// Adds a stylesheet (keyframes + animation rules) after collect(), before bind().
	void add_css(const std::string &css);
	// Moves every CSS animation whose name starts with prefix to begin at start (+ its own delay).
	void retime(std::string_view prefix, double start);
	// Applies animated values for document time t (seconds).
	void apply(double t);
	bool animated() const;
	// Length of one full playback in seconds; < 0 if it never ends (loops/indefinite).
	double duration() const;

private:
	struct State;
	std::unique_ptr<State> s;
};

double path_length(const std::string &d);
// Evaluates a CSS timing function (linear, ease*, cubic-bezier(), steps()) at x in [0, 1].
double ease(const std::string &easing, double x);

} // namespace vector::svg

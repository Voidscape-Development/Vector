#pragma once

#include "common.hpp"
#include "svg/animation.hpp"
#include "svg/presets.hpp"

#include <map>

namespace vector::svg {

struct Options {
	std::map<uint32_t, RGBA> remap; // original rgb -> replacement
	std::string css;                // injected stylesheet (may contain @keyframes)
	std::string current_color;      // value for currentColor, empty = unchanged
	float fill_opacity = 1, stroke_opacity = 1;
	bool fit_content = false; // crop viewBox to the drawn content (text)
	float padding = 0;
	Timeline timeline;       // intro / loop / outro presets
	double outro_at = never; // document time the outro starts
	Keyframes keys;          // editor tracks
};

// Post-raster paint applied to the whole image (keeps alpha, replaces color).
struct Paint {
	enum Mode { None, Solid, Linear, Radial } mode = None;
	RGBA c1{255, 255, 255, 255}, c2{0, 0, 0, 255};
	float angle = 0;
};
void apply_paint(Frame &f, const Paint &p, float opacity);
// SVG paint server for generated documents; appends any gradient to defs and returns the fill value.
std::string paint_svg(const Paint &p, const std::string &id, std::string &defs);
std::string xml_escape(const std::string &s);
// Gives every element without an id a stable one from its position ("__p0_2" = 3rd child of the 1st child),
// so editor selectors survive option changes. Model::load does this first; the editor's tree matches it.
void assign_ids(pugi::xml_node root);

class Model {
public:
	static std::unique_ptr<Model> load(const std::string &text, const Options &opts, std::string &error);
	std::shared_ptr<Frame> render(double t, uint32_t w, uint32_t h);

	float width = 0, height = 0;
	std::vector<uint32_t> colors; // distinct original colors, document order
	bool animated() const { return anim.animated(); }
	// Preset timelines are open-ended (the outro is triggered at runtime), so report no fixed length.
	double duration() const { return timed ? -1 : anim.duration(); }
	void set_outro(double at) { anim.retime("vec-out", at); }
	lunasvg::Document *document() const { return doc.get(); }

private:
	std::unique_ptr<lunasvg::Document> doc;
	Animator anim;
	bool has_text = false, timed = false;
};

} // namespace vector::svg

#include "svg/presets.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vector::svg {

// Minimal "{}" formatter (std::format with floating point needs macOS 13.3+).
static std::string arg(double v)
{
	char b[32];
	snprintf(b, sizeof b, "%g", v);
	return b;
}
static std::string arg(const std::string &v)
{
	return v;
}
template<class... A> static std::string sf(const char *f, const A &...a)
{
	std::string parts[] = {arg(a)..., ""}, out = f;
	size_t pos = 0;
	for (auto &part : parts)
		if ((pos = out.find("{}", pos)) != std::string::npos) {
			out.replace(pos, 2, part);
			pos += part.size();
		}
	return out;
}

const std::vector<Preset> &entrance_presets()
{
	static const std::vector<Preset> v = {
		{"none", "Preset.None"},
		{"fade", "Preset.Fade"},
		{"zoom", "Preset.Zoom"},
		{"pop", "Preset.Pop"},
		{"slide-left", "Preset.SlideLeft"},
		{"slide-right", "Preset.SlideRight"},
		{"slide-up", "Preset.SlideUp"},
		{"slide-down", "Preset.SlideDown"},
		{"drop", "Preset.Drop"},
		{"spin", "Preset.SpinIn"},
		{"flip-x", "Preset.FlipX"},
		{"flip-y", "Preset.FlipY"},
		{"draw", "Preset.Draw"},
	};
	return v;
}

const std::vector<Preset> &emphasis_presets()
{
	static const std::vector<Preset> v = {
		{"none", "Preset.None"},           {"spin", "Preset.Spin"},       {"pulse", "Preset.Pulse"},
		{"heartbeat", "Preset.Heartbeat"}, {"breathe", "Preset.Breathe"}, {"blink", "Preset.Blink"},
		{"bounce", "Preset.Bounce"},       {"float", "Preset.Float"},     {"shake", "Preset.Shake"},
		{"swing", "Preset.Swing"},         {"wobble", "Preset.Wobble"},   {"color", "Preset.ColorCycle"},
	};
	return v;
}

const std::vector<Preset> &easings()
{
	static const std::vector<Preset> v = {
		{"linear", "Easing.Linear"},
		{"ease", "Easing.Ease"},
		{"ease-in", "Easing.In"},
		{"ease-out", "Easing.Out"},
		{"ease-in-out", "Easing.InOut"},
		{"cubic-bezier(0.34,1.56,0.64,1)", "Easing.BackOut"},
		{"cubic-bezier(0.36,0,0.66,-0.56)", "Easing.BackIn"},
		{"cubic-bezier(0.16,1,0.3,1)", "Easing.ExpoOut"},
	};
	return v;
}

// Outros play entrance keyframes in reverse; mirror the curve so the chosen easing reads the same.
static std::string mirror(const std::string &e)
{
	static const std::vector<std::pair<std::string, std::string>> named = {
		{"ease", "cubic-bezier(0.25,0.1,0.25,1)"},
		{"ease-in", "cubic-bezier(0.42,0,1,1)"},
		{"ease-out", "cubic-bezier(0,0,0.58,1)"},
		{"ease-in-out", "cubic-bezier(0.42,0,0.58,1)"}};
	std::string s = e;
	for (auto &[k, v] : named)
		if (s == k)
			s = v;
	double a, b, c, d;
	if (sscanf(s.c_str(), "cubic-bezier(%lf,%lf,%lf,%lf)", &a, &b, &c, &d) != 4)
		return s;
	return sf("cubic-bezier({},{},{},{})", 1 - c, 1 - d, 1 - a, 1 - b);
}

static std::string entrance(const std::string &id, double w, double h)
{
	if (id == "fade")
		return "from{opacity:0}";
	if (id == "zoom")
		return "from{opacity:0;transform:scale(0)}";
	if (id == "pop")
		return "0%{opacity:0;transform:scale(0)}70%{opacity:1;transform:scale(1.12)}";
	if (id == "slide-left")
		return sf("from{transform:translateX({}px)}", -w);
	if (id == "slide-right")
		return sf("from{transform:translateX({}px)}", w);
	if (id == "slide-up")
		return sf("from{transform:translateY({}px)}", h);
	if (id == "slide-down")
		return sf("from{transform:translateY({}px)}", -h);
	if (id == "drop")
		return sf("0%{opacity:0;transform:translateY({}px)}60%{opacity:1;transform:translateY({}px)}"
			  "80%{transform:translateY({}px)}",
			  -h, 0.06 * h, -0.03 * h);
	if (id == "spin")
		return "from{opacity:0;transform:rotate(-180deg) scale(0)}";
	if (id == "flip-x")
		return "from{transform:scaleX(0)}";
	if (id == "flip-y")
		return "from{transform:scaleY(0)}";
	return "";
}

static std::string emphasis(const Timeline &tl, double w, double h)
{
	const std::string &id = tl.loop.preset;
	double a = tl.amount;
	if (id == "spin")
		return "from{transform:rotate(0deg)}to{transform:rotate(360deg)}";
	if (id == "pulse")
		return sf("0%,100%{transform:scale(1)}50%{transform:scale({})}", 1 + 0.15 * a);
	if (id == "heartbeat")
		return sf("0%,28%,70%,100%{transform:scale(1)}14%,42%{transform:scale({})}", 1 + 0.2 * a);
	if (id == "breathe")
		return sf("0%,100%{opacity:1}50%{opacity:{}}", std::clamp(1 - 0.6 * a, 0.0, 1.0));
	if (id == "blink")
		return "0%,45%{opacity:1}50%,95%{opacity:0}";
	if (id == "bounce" || id == "float")
		return sf("0%,100%{transform:translateY(0px)}50%{transform:translateY({}px)}",
			  -(id == "bounce" ? 0.12 : 0.05) * a * h);
	if (id == "shake") {
		double d = 0.03 * a * w;
		return sf("0%,100%{transform:translateX(0px)}10%,30%,50%,70%,90%{transform:translateX({}px)}"
			  "20%,40%,60%,80%{transform:translateX({}px)}",
			  -d, d);
	}
	if (id == "swing")
		return sf("0%,100%{transform:rotate(0deg)}20%{transform:rotate({}deg)}40%{transform:rotate({}deg)}"
			  "60%{transform:rotate({}deg)}80%{transform:rotate({}deg)}",
			  15 * a, -10 * a, 5 * a, -5 * a);
	if (id == "wobble")
		return sf("0%,100%{transform:skewX(0deg)}25%{transform:skewX({}deg)}50%{transform:skewX({}deg)}"
			  "75%{transform:skewX({}deg)}",
			  -10 * a, 8 * a, -4 * a);
	if (id == "color")
		return sf("0%,100%{fill:{}}50%{fill:{}}", hex(tl.color1), hex(tl.color2));
	return "";
}

std::string timeline_css(const Timeline &tl, double w, double h,
			 const std::vector<std::pair<std::string, double>> &strokes)
{
	std::string css;
	std::vector<std::pair<std::string, std::vector<std::string>>> rules; // selector -> animations, in cascade order
	auto add = [&](const std::string &sel, const std::string &anim) {
		auto it = std::find_if(rules.begin(), rules.end(), [&](auto &r) { return r.first == sel; });
		(it == rules.end() ? rules.emplace_back(sel, std::vector<std::string>{}).second : it->second)
			.push_back(anim);
	};
	auto anim = [](const std::string &name, const Clip &c, double delay, const std::string &count, const char *dir,
		       const char *fill) {
		bool rev = !strcmp(dir, "reverse");
		return sf("{} {}s {} {}s {} {} {}", name, std::max(c.duration, 0.01), rev ? mirror(c.easing) : c.easing,
			  delay, count, dir, fill);
	};

	bool color = tl.loop.preset == "color";
	std::string loop_sel = !tl.loop_target.empty() ? tl.loop_target
			       : color                 ? std::string("#") + root_id + " *"
						       : std::string("#") + root_id;
	std::string origin = tl.loop.preset == "swing" ? "50% 0%" : "50% 50%";
	if (tl.loop.on()) {
		css += "@keyframes vec-loop{" + emphasis(tl, w, h) + "}";
		css += loop_sel + "{transform-origin:" + origin +
		       (tl.loop_target.empty() ? "" : ";transform-box:fill-box") + "}";
		add(loop_sel, anim("vec-loop", tl.loop, tl.intro_end() + tl.loop.delay,
				   tl.loop_count > 0 ? sf("{}", tl.loop_count) : "infinite",
				   tl.loop_alternate ? "alternate" : "normal", "none"));
	}

	css += std::string("#") + fx_id + "{transform-origin:50% 50%}";
	for (bool out : {false, true}) {
		const Clip &c = out ? tl.outro : tl.intro;
		if (!c.on())
			continue;
		// Outros start at delay 0 and are moved to the trigger time with Animator::retime("vec-out").
		std::string pre = out ? "vec-out" : "vec-in";
		double delay = out ? 0 : c.delay;
		const char *fill = out ? "forwards" : "both", *dir = out ? "reverse" : "normal";
		if (c.preset == "draw") {
			css += "@keyframes " + pre + "-fill{0%,60%{fill-opacity:0}";
			add(std::string("#") + root_id + " *", anim(pre + "-fill", c, delay, "1", dir, fill));
			for (auto &[id, len] : strokes) {
				css += sf("@keyframes {}-d{}{from{stroke-dashoffset:{}}to{stroke-dashoffset:0}}", pre,
					  id, len);
				add("#" + id, anim(pre + "-d" + id, c, delay, "1", dir, fill));
				add("#" + id, anim(pre + "-fill", c, delay, "1", dir, fill));
			}
		} else {
			css += "@keyframes " + pre + "{" + entrance(c.preset, w, h) + "}";
			add(std::string("#") + fx_id, anim(pre, c, delay, "1", dir, fill));
		}
	}
	// One "animation" list per selector; per-element draw rules come after the wildcard so they win.
	for (auto &[sel, list] : rules) {
		std::string joined;
		for (auto &a : list)
			joined += (joined.empty() ? "" : ", ") + a;
		css += sel + "{animation:" + joined + "}";
	}
	return css;
}

} // namespace vector::svg

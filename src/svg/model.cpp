#include "svg/model.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <cstring>
#include <numbers>
#include <regex>
#include <set>
#include <sstream>

namespace vector::svg {

static const std::set<std::string, std::less<>> color_props = {"fill",        "stroke",         "stop-color", "color",
							       "flood-color", "lighting-color", "solid-color"};

// lunasvg's glyph caches are shared; serialize documents that render text.
static std::mutex text_mutex;

static std::string css_color(RGBA c)
{
	if (c.a == 255)
		return hex(c);
	char buf[48];
	snprintf(buf, sizeof buf, "rgba(%d,%d,%d,%.3f)", c.r, c.g, c.b, c.a / 255.0);
	return buf;
}

namespace {
struct Remapper {
	const Options &opts;
	std::vector<uint32_t> &found;

	std::string value(const std::string &v)
	{
		RGBA c;
		if (!parse_color(v, c) || trim(v) == "transparent")
			return v;
		if (std::find(found.begin(), found.end(), c.rgb()) == found.end())
			found.push_back(c.rgb());
		auto it = opts.remap.find(c.rgb());
		if (it == opts.remap.end())
			return v;
		RGBA n = it->second;
		n.a = uint8_t(c.a * n.a / 255);
		return css_color(n);
	}

	std::string list(const std::string &v)
	{
		std::string out;
		std::stringstream ss(v);
		for (std::string item; std::getline(ss, item, ';');)
			out += (out.empty() ? "" : ";") + value(item);
		return out;
	}

	std::string css(const std::string &text)
	{
		static const std::regex decl(R"(([A-Za-z-]+)(\s*:\s*)([^;}{!]+))");
		std::string out;
		auto last = text.cbegin();
		for (std::sregex_iterator it(text.begin(), text.end(), decl), end; it != end; ++it) {
			auto &m = *it;
			out.append(last, m[0].first);
			out += color_props.contains(m[1].str()) ? m[1].str() + m[2].str() + value(m[3].str())
								: m[0].str();
			last = m[0].second;
		}
		return out.append(last, text.cend());
	}

	void walk(pugi::xml_node n)
	{
		for (auto attr : n.attributes()) {
			std::string_view name = attr.name();
			if (color_props.contains(name))
				attr.set_value(value(attr.value()).c_str());
			else if (name == "style")
				attr.set_value(css(attr.value()).c_str());
		}
		std::string_view tag = n.name();
		if ((tag == "animate" || tag == "set" || tag == "animateColor") &&
		    color_props.contains(std::string_view(n.attribute("attributeName").value()))) {
			for (const char *k : {"values", "from", "to", "by"})
				if (auto a = n.attribute(k))
					a.set_value(list(a.value()).c_str());
		}
		for (auto c : n.children()) {
			if (tag == "style" && (c.type() == pugi::node_pcdata || c.type() == pugi::node_cdata))
				c.set_value(css(c.value()).c_str());
			else if (c.type() == pugi::node_element)
				walk(c);
		}
	}
};
} // namespace

void assign_ids(pugi::xml_node root)
{
	std::function<void(pugi::xml_node, const std::string &)> walk = [&](pugi::xml_node n, const std::string &path) {
		int i = 0;
		for (auto c : n.children()) {
			if (c.type() != pugi::node_element)
				continue;
			std::string p = path + (path.empty() ? "" : "_") + std::to_string(i++);
			if (!c.attribute("id"))
				c.append_attribute("id") = ("__p" + p).c_str();
			walk(c, p);
		}
	};
	walk(root, "");
}

// Compiles editor tracks to per-element CSS keyframes. Transform tracks of one element are merged into a
// single transform (translate, then rotate/scale about the element's center, then its own transform);
// segments whose tracks disagree on easing are sampled so every track keeps its own curve.
static std::string editor_css(const Keyframes &kf, lunasvg::Document &doc)
{
	static const std::set<std::string> xf = {"x", "y", "scale", "rotate"};
	double len = std::max(kf.length, 0.01);
	std::string css, spec = sf(" {}s linear 0s {} normal both", len, kf.loop ? "infinite" : "1");
	auto pct = [&](double t) {
		return sf("{}%", std::clamp(t / len, 0.0, 1.0) * 100);
	};
	auto num = [](const Key &k) {
		return strtod(k.value.c_str(), nullptr);
	};
	auto value = [&](const Track &tr, double t) {
		auto &k = tr.keys;
		if (t <= k.front().t)
			return num(k.front());
		if (t >= k.back().t)
			return num(k.back());
		size_t i = std::upper_bound(k.begin(), k.end(), t, [](double v, const Key &x) { return v < x.t; }) -
			   k.begin() - 1;
		double f = (t - k[i].t) / std::max(k[i + 1].t - k[i].t, 1e-9);
		return num(k[i]) + (num(k[i + 1]) - num(k[i])) * ease(k[i].easing, f);
	};
	auto key_at = [](const Track &tr, double t) -> const Key * {
		for (auto &k : tr.keys)
			if (std::abs(k.t - t) < 1e-6)
				return &k;
		return nullptr;
	};
	std::vector<std::pair<std::string, std::vector<std::string>>> rules; // element id -> animations
	int n = 0;
	std::vector<std::string> targets;
	for (auto &tr : kf.tracks)
		if (!tr.keys.empty() && std::find(targets.begin(), targets.end(), tr.target) == targets.end())
			targets.push_back(tr.target);
	for (auto &target : targets) {
		std::vector<const Track *> xs, others;
		for (auto &tr : kf.tracks)
			if (tr.target == target && !tr.keys.empty())
				(xf.contains(tr.prop) ? xs : others).push_back(&tr);
		for (auto &el : doc.querySelectorAll(target)) {
			std::string id = el.getAttribute("id");
			if (id.empty())
				continue;
			auto &list = rules.emplace_back(id, std::vector<std::string>{}).second;
			for (auto *tr : others) {
				std::string name = sf("vec-ed{}", n++);
				css += "@keyframes " + name + "{";
				if (tr->keys.front().t > 0)
					css += "0%{" + tr->prop + ":" + tr->keys.front().value + "}";
				for (auto &k : tr->keys)
					css += pct(k.t) + "{" + tr->prop + ":" + k.value +
					       ";animation-timing-function:" + k.easing + "}";
				css += "100%{" + tr->prop + ":" + tr->keys.back().value + "}}";
				list.push_back(name + spec);
			}
			if (xs.empty())
				continue;
			auto bb = el.getBoundingBox();
			double cx = bb.x + bb.w / 2, cy = bb.y + bb.h / 2;
			std::string base = el.getAttribute("transform");
			auto frame = [&](double t) {
				double v[4] = {0, 0, 1, 0}; // x y scale rotate
				for (auto *tr : xs)
					v[tr->prop == "x"       ? 0
					  : tr->prop == "y"     ? 1
					  : tr->prop == "scale" ? 2
								: 3] = value(*tr, t);
				return sf("translate({} {}) {} translate({} {}) rotate({}) scale({}) translate({} {})",
					  v[0], v[1], base, cx, cy, v[3], v[2], -cx, -cy);
			};
			std::set<double> times = {0, len};
			for (auto *tr : xs)
				for (auto &k : tr->keys)
					if (k.t > 0 && k.t < len)
						times.insert(k.t);
			std::vector<double> ts(times.begin(), times.end());
			std::string name = sf("vec-ed{}", n++);
			css += "@keyframes " + name + "{";
			for (size_t i = 0; i + 1 < ts.size(); i++) {
				double a = ts[i], b = ts[i + 1];
				std::string e;
				bool exact = true;
				for (auto *tr : xs) {
					if (value(*tr, a) == value(*tr, b))
						continue;
					const Key *k = key_at(*tr, a);
					if (!k || !key_at(*tr, b) || (!e.empty() && e != k->easing))
						exact = false;
					else
						e = k->easing;
				}
				int steps = exact ? 1 : 12;
				for (int j = 0; j < steps; j++) {
					double t = a + (b - a) * j / steps;
					css += pct(t) + "{transform:" + frame(t) +
					       ";animation-timing-function:" + (exact && !e.empty() ? e : "linear") +
					       "}";
				}
			}
			css += "100%{transform:" + frame(len) + "}}";
			list.push_back(name + spec);
		}
	}
	for (auto &[id, list] : rules) {
		std::string joined;
		for (auto &a : list)
			joined += (joined.empty() ? "" : ", ") + a;
		css += "#" + id + "{animation:" + joined + "}";
	}
	return css;
}

std::unique_ptr<Model> Model::load(const std::string &text, const Options &opts, std::string &error)
{
	pugi::xml_document xml;
	auto res = xml.load_buffer(text.data(), text.size(), pugi::parse_default | pugi::parse_ws_pcdata_single);
	pugi::xml_node root = xml.child("svg");
	if (!res || !root) {
		error = res ? "No <svg> root element" : std::string("XML error: ") + res.description();
		return nullptr;
	}

	assign_ids(root);
	auto model = std::make_unique<Model>();
	Remapper{opts, model->colors}.walk(root);

	std::string css = opts.css;
	if (opts.fill_opacity < 1)
		css += "\n* { fill-opacity: " + std::to_string(opts.fill_opacity) + " !important; }";
	if (opts.stroke_opacity < 1)
		css += "\n* { stroke-opacity: " + std::to_string(opts.stroke_opacity) + " !important; }";
	if (!trim(css).empty())
		root.append_child("style").append_child(pugi::node_pcdata).set_value(css.c_str());
	if (!opts.current_color.empty()) {
		root.remove_attribute("color");
		root.append_attribute("color") = opts.current_color.c_str();
	}

	// Presets animate two wrapper groups: the outer one for intro/outro, the inner one for the loop.
	const Timeline &tl = opts.timeline;
	model->timed = tl.active();
	if (model->timed) {
		std::vector<pugi::xml_node> content;
		for (auto c : root.children())
			if (c.type() == pugi::node_element && strcmp(c.name(), "style") && strcmp(c.name(), "defs"))
				content.push_back(c);
		auto fx = root.append_child("g");
		fx.append_attribute("id") = fx_id;
		auto inner = fx.append_child("g");
		inner.append_attribute("id") = root_id;
		for (auto c : content)
			inner.append_move(c);
	}
	model->anim.collect(root);

	// "Draw" presets reveal strokes with a dash the length of each shape (lunasvg has no pathLength).
	std::vector<std::pair<std::string, double>> strokes;
	if (tl.draws())
		for (auto n : root.find_child_by_attribute("g", "id", fx_id).select_nodes(".//*")) {
			pugi::xml_node e = n.node();
			std::string_view t = e.name();
			auto f = [&](const char *k) {
				return e.attribute(k).as_double();
			};
			double len = 0, pi = std::numbers::pi;
			if (t == "path")
				len = path_length(e.attribute("d").value());
			else if (t == "rect")
				len = 2 * (f("width") + f("height"));
			else if (t == "circle")
				len = 2 * pi * f("r");
			else if (t == "ellipse")
				len = pi * (3 * (f("rx") + f("ry")) -
					    std::sqrt((3 * f("rx") + f("ry")) * (f("rx") + 3 * f("ry"))));
			else if (t == "line")
				len = std::hypot(f("x2") - f("x1"), f("y2") - f("y1"));
			else if (t == "polyline" || t == "polygon")
				len = path_length(std::string("M") + e.attribute("points").value() +
						  (t == "polygon" ? "Z" : ""));
			if (len <= 0 || e.attribute("stroke-dasharray"))
				continue;
			len = std::ceil(len) + 1;
			e.append_attribute("stroke-dasharray") =
				(std::to_string(len) + " " + std::to_string(len)).c_str();
			strokes.emplace_back(e.attribute("id").value(), len);
		}
	model->has_text = root.find_node([](pugi::xml_node n) { return !strcmp(n.name(), "text"); });

	std::ostringstream out;
	xml.save(out, "", pugi::format_raw | pugi::format_no_declaration);
	std::unique_lock lock(text_mutex, std::defer_lock);
	if (model->has_text)
		lock.lock();
	model->doc = lunasvg::Document::loadFromData(out.str());
	if (!model->doc) {
		error = "Failed to parse SVG";
		return nullptr;
	}
	if (opts.fit_content) {
		auto box = model->doc->boundingBox();
		float p = opts.padding;
		auto root_el = model->doc->documentElement();
		root_el.setAttribute("viewBox", std::to_string(box.x - p) + " " + std::to_string(box.y - p) + " " +
							std::to_string(box.w + 2 * p) + " " +
							std::to_string(box.h + 2 * p));
		root_el.setAttribute("width", std::to_string(std::max(1.f, box.w + 2 * p)));
		root_el.setAttribute("height", std::to_string(std::max(1.f, box.h + 2 * p)));
	}
	if (model->timed || opts.keys.active()) {
		auto root_el = model->doc->documentElement();
		std::string box = root_el.getAttribute("viewBox");
		std::replace(box.begin(), box.end(), ',', ' ');
		std::istringstream vb(box);
		double x = 0, y = 0, w = model->doc->width(), h = model->doc->height();
		if (!(vb >> x >> y >> w >> h)) {
			x = y = 0;
			w = model->doc->width();
			h = model->doc->height();
		}
		if (model->timed)
			model->anim.add_css(timeline_css(tl, w, h, strokes));
		if (opts.keys.active())
			model->anim.add_css(editor_css(opts.keys, *model->doc));
		if (tl.margin > 0 &&
		    (tl.overflows() ||
		     opts.keys.active())) { // grow the canvas so scaling/moving presets are not clipped
			double mx = w * tl.margin, my = h * tl.margin, sx = model->doc->width() / w,
			       sy = model->doc->height() / h;
			root_el.setAttribute("viewBox", std::to_string(x - mx) + " " + std::to_string(y - my) + " " +
								std::to_string(w + 2 * mx) + " " +
								std::to_string(h + 2 * my));
			root_el.setAttribute("width", std::to_string((w + 2 * mx) * sx));
			root_el.setAttribute("height", std::to_string((h + 2 * my) * sy));
		}
	}
	model->anim.bind(*model->doc);
	model->set_outro(opts.outro_at);
	model->width = model->doc->width();
	model->height = model->doc->height();
	if (model->width <= 0 || model->height <= 0) {
		error = "SVG has no size (missing width/height/viewBox)";
		return nullptr;
	}
	return model;
}

std::shared_ptr<Frame> Model::render(double t, uint32_t w, uint32_t h)
{
	std::unique_lock lock(text_mutex, std::defer_lock);
	if (has_text)
		lock.lock();
	if (anim.animated())
		anim.apply(t);
	lunasvg::Bitmap bmp((int)w, (int)h);
	if (bmp.isNull())
		return nullptr;
	bmp.clear(0);
	doc->render(bmp, lunasvg::Matrix(w / width, 0, 0, h / height, 0, 0));
	auto f = std::make_shared<Frame>();
	f->width = w;
	f->height = h;
	f->pixels.resize(size_t(w) * h * 4);
	for (uint32_t y = 0; y < h; y++)
		memcpy(f->pixels.data() + size_t(y) * w * 4, bmp.data() + size_t(y) * bmp.stride(), size_t(w) * 4);
	return f;
}

void apply_paint(Frame &f, const Paint &p, float opacity)
{
	if (p.mode == Paint::None && opacity >= 1)
		return;
	float rad = p.angle * std::numbers::pi_v<float> / 180, dx = std::cos(rad), dy = std::sin(rad);
	float cx = f.width / 2.f, cy = f.height / 2.f;
	float extent = std::abs(dx) * cx + std::abs(dy) * cy, rmax = std::hypot(cx, cy);
	for (uint32_t y = 0; y < f.height; y++) {
		uint8_t *px = f.pixels.data() + size_t(y) * f.width * 4;
		for (uint32_t x = 0; x < f.width; x++, px += 4) {
			float a = px[3] * opacity;
			if (p.mode == Paint::None) {
				for (int i = 0; i < 4; i++)
					px[i] = uint8_t(px[i] * opacity + 0.5f);
				continue;
			}
			float t = 0;
			if (p.mode == Paint::Linear)
				t = extent > 0 ? ((x - cx) * dx + (y - cy) * dy) / extent * 0.5f + 0.5f : 0;
			else if (p.mode == Paint::Radial)
				t = std::hypot(x - cx, y - cy) / rmax;
			t = std::clamp(t, 0.f, 1.f);
			auto mix = [&](uint8_t u, uint8_t v) {
				return u + (v - u) * t;
			};
			float ca = mix(p.c1.a, p.c2.a) / 255.f * a / 255.f;
			px[0] = uint8_t(mix(p.c1.b, p.c2.b) * ca + 0.5f);
			px[1] = uint8_t(mix(p.c1.g, p.c2.g) * ca + 0.5f);
			px[2] = uint8_t(mix(p.c1.r, p.c2.r) * ca + 0.5f);
			px[3] = uint8_t(ca * 255 + 0.5f);
		}
	}
}

std::string paint_svg(const Paint &p, const std::string &id, std::string &defs)
{
	if (p.mode == Paint::None || p.mode == Paint::Solid)
		return css_color(p.c1);
	auto stops = "<stop offset=\"0\" stop-color=\"" + css_color(p.c1) + "\"/><stop offset=\"1\" stop-color=\"" +
		     css_color(p.c2) + "\"/>";
	if (p.mode == Paint::Radial) {
		defs += "<radialGradient id=\"" + id + "\">" + stops + "</radialGradient>";
	} else {
		float rad = p.angle * std::numbers::pi_v<float> / 180, dx = std::cos(rad) / 2, dy = std::sin(rad) / 2;
		char buf[160];
		snprintf(buf, sizeof buf, "<linearGradient id=\"%s\" x1=\"%.4f\" y1=\"%.4f\" x2=\"%.4f\" y2=\"%.4f\">",
			 id.c_str(), 0.5 - dx, 0.5 - dy, 0.5 + dx, 0.5 + dy);
		defs += buf + stops + "</linearGradient>";
	}
	return "url(#" + id + ")";
}

std::string xml_escape(const std::string &s)
{
	std::string out;
	for (char c : s)
		out += c == '&'   ? "&amp;"
		       : c == '<' ? "&lt;"
		       : c == '>' ? "&gt;"
		       : c == '"' ? "&quot;"
				  : std::string(1, c);
	return out;
}

} // namespace vector::svg

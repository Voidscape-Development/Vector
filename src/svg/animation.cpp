#include "svg/animation.hpp"
#include "common.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>

namespace vector::svg {

static constexpr double INF = std::numeric_limits<double>::infinity();
using Decls = std::vector<std::pair<std::string, std::string>>;

/* ---------------------------------------------------------------- values -- */

// A value split into numbers and the text between them, so any two values with the
// same "skeleton" (paths, transforms, lists, colors, lengths) interpolate number-wise.
struct Value {
	std::vector<std::string> text; // text.size() == nums.size() + 1
	std::vector<double> nums;
	bool color = false;
	bool same_shape(const Value &o) const { return text == o.text && color == o.color; }
};

static bool num_start(const std::string &s, size_t i)
{
	char c = s[i], n = i + 1 < s.size() ? s[i + 1] : 0;
	char p = i ? s[i - 1] : 0;
	if (std::isalpha((unsigned char)p) || p == '_' || p == '#')
		return false;
	if (std::isdigit((unsigned char)c))
		return true;
	if (c == '.')
		return std::isdigit((unsigned char)n);
	if (c == '-' || c == '+')
		return std::isdigit((unsigned char)n) ||
		       (n == '.' && i + 2 < s.size() && std::isdigit((unsigned char)s[i + 2]));
	return false;
}

static Value parse_value(const std::string &raw)
{
	Value v;
	RGBA c;
	std::string s = trim(raw);
	if (parse_color(s, c)) {
		v.color = true;
		v.text = {"rgba(", ",", ",", ",", ")"};
		v.nums = {double(c.r), double(c.g), double(c.b), c.a / 255.0};
		return v;
	}
	std::string cur;
	for (size_t i = 0; i < s.size();) {
		if (num_start(s, i)) {
			char *end;
			double d = strtod(s.c_str() + i, &end);
			v.text.push_back(cur);
			v.nums.push_back(d);
			cur.clear();
			i = end - s.c_str();
		} else {
			cur += s[i++];
		}
	}
	v.text.push_back(cur);
	return v;
}

static std::string fmt(double d)
{
	char buf[32];
	snprintf(buf, sizeof buf, "%.4f", std::abs(d) < 1e-9 ? 0.0 : d);
	std::string s = buf;
	s.erase(s.find_last_not_of('0') + 1);
	if (s.back() == '.')
		s.pop_back();
	return s;
}

static std::string str(const Value &v)
{
	std::string out = v.text[0];
	for (size_t i = 0; i < v.nums.size(); i++) {
		double n = v.nums[i];
		if (v.color)
			n = i < 3 ? std::clamp(std::round(n), 0.0, 255.0) : std::clamp(n, 0.0, 1.0);
		out += fmt(n) + v.text[i + 1];
	}
	return out;
}

static Value lerp(const Value &a, const Value &b, double t)
{
	if (!a.same_shape(b))
		return t < 0.5 ? a : b;
	Value r = a;
	for (size_t i = 0; i < r.nums.size(); i++)
		r.nums[i] = a.nums[i] + (b.nums[i] - a.nums[i]) * t;
	return r;
}

static Value add(const Value &a, const Value &b, double k = 1.0)
{
	if (!a.same_shape(b))
		return b;
	Value r = a;
	for (size_t i = 0; i < r.nums.size(); i++)
		r.nums[i] += b.nums[i] * k;
	return r;
}

static double distance(const Value &a, const Value &b)
{
	if (!a.same_shape(b))
		return 0;
	double d = 0;
	for (size_t i = 0; i < a.nums.size(); i++)
		d += (a.nums[i] - b.nums[i]) * (a.nums[i] - b.nums[i]);
	return std::sqrt(d);
}

// Identity transform list with the same functions as v (CSS "none" interpolation).
static Value identity_like(const Value &v)
{
	Value r = v;
	std::string fn;
	size_t idx = 0;
	for (size_t i = 0; i < r.nums.size(); i++, idx++) {
		const std::string &t = r.text[i];
		if (size_t p = t.rfind('('); p != std::string::npos) {
			std::string head = t.substr(0, p);
			size_t b = head.find_last_of(" )");
			fn = trim(b == std::string::npos ? head : head.substr(b + 1));
			idx = 0;
		}
		r.nums[i] = fn == "scale" ? 1 : fn == "matrix" ? (idx == 0 || idx == 3 ? 1 : 0) : 0;
	}
	return r;
}

/* ---------------------------------------------------------------- easing -- */

struct Bezier {
	double x1 = 0, y1 = 0, x2 = 1, y2 = 1;
	double operator()(double x) const
	{
		auto bx = [&](double t) {
			return 3 * (1 - t) * (1 - t) * t * x1 + 3 * (1 - t) * t * t * x2 + t * t * t;
		};
		auto by = [&](double t) {
			return 3 * (1 - t) * (1 - t) * t * y1 + 3 * (1 - t) * t * t * y2 + t * t * t;
		};
		double lo = 0, hi = 1, t = x;
		for (int i = 0; i < 40; i++) {
			t = (lo + hi) / 2;
			(bx(t) < x ? lo : hi) = t;
		}
		return by(t);
	}
};

struct Easing {
	enum { Linear, Curve, Steps } kind = Linear;
	Bezier curve;
	int steps = 1;
	bool jump_start = false, jump_end = true;

	double operator()(double x) const
	{
		if (kind == Curve)
			return curve(x);
		if (kind == Steps) {
			int jumps = steps + (jump_start && jump_end) - (!jump_start && !jump_end);
			double s = std::floor(x * steps) + (jump_start ? 1 : 0);
			return std::clamp(s / std::max(jumps, 1), 0.0, 1.0);
		}
		return x;
	}

	static Easing parse(std::string s)
	{
		Easing e;
		s = trim(s);
		auto curve = [&](double a, double b, double c, double d) {
			e.kind = Curve;
			e.curve = {a, b, c, d};
		};
		if (s == "ease")
			curve(0.25, 0.1, 0.25, 1);
		else if (s == "ease-in")
			curve(0.42, 0, 1, 1);
		else if (s == "ease-out")
			curve(0, 0, 0.58, 1);
		else if (s == "ease-in-out")
			curve(0.42, 0, 0.58, 1);
		else if (s.starts_with("cubic-bezier")) {
			Value v = parse_value(s);
			if (v.nums.size() == 4)
				curve(v.nums[0], v.nums[1], v.nums[2], v.nums[3]);
		} else if (s == "step-start" || s == "step-end" || s.starts_with("steps")) {
			e.kind = Steps;
			Value v = parse_value(s);
			e.steps = v.nums.empty() ? 1 : std::max(1, int(v.nums[0]));
			bool start = s == "step-start" || s.find("start") != std::string::npos;
			e.jump_start = start || s.find("both") != std::string::npos;
			e.jump_end = !start && s.find("none") == std::string::npos;
		}
		return e;
	}
};

/* ------------------------------------------------------------ motion path -- */

struct Poly {
	std::vector<double> x, y, len;

	void point(double px, double py, bool jump = false)
	{
		double l = len.empty() ? 0 : len.back() + (jump ? 0 : std::hypot(px - x.back(), py - y.back()));
		x.push_back(px);
		y.push_back(py);
		len.push_back(l);
	}
	double total() const { return len.empty() ? 0 : len.back(); }

	void at(double d, double &px, double &py, double &angle) const
	{
		px = py = angle = 0;
		if (x.empty())
			return;
		size_t i = std::upper_bound(len.begin(), len.end(), d) - len.begin();
		i = std::clamp<size_t>(i, 1, x.size() - 1);
		if (x.size() == 1) {
			px = x[0];
			py = y[0];
			return;
		}
		double seg = len[i] - len[i - 1], f = seg > 0 ? std::clamp((d - len[i - 1]) / seg, 0.0, 1.0) : 1;
		px = x[i - 1] + (x[i] - x[i - 1]) * f;
		py = y[i - 1] + (y[i] - y[i - 1]) * f;
		angle = std::atan2(y[i] - y[i - 1], x[i] - x[i - 1]) * 180 / std::numbers::pi;
	}
};

static Poly flatten_path(const std::string &d)
{
	Poly poly;
	size_t i = 0, n = d.size();
	char cmd = 0, prev = 0;
	double cx = 0, cy = 0, sx = 0, sy = 0, qx = 0, qy = 0;
	auto skip = [&] {
		while (i < n && (std::isspace((unsigned char)d[i]) || d[i] == ','))
			i++;
	};
	auto num = [&](double &v) {
		skip();
		char *end;
		v = strtod(d.c_str() + i, &end);
		if (end == d.c_str() + i)
			return false;
		i = end - d.c_str();
		return true;
	};
	auto flag = [&](double &v) {
		skip();
		if (i < n && (d[i] == '0' || d[i] == '1')) {
			v = d[i++] - '0';
			return true;
		}
		return false;
	};
	auto cubic = [&](double x1, double y1, double x2, double y2, double x, double y) {
		for (int k = 1; k <= 16; k++) {
			double t = k / 16.0, u = 1 - t;
			poly.point(u * u * u * cx + 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t * x,
				   u * u * u * cy + 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t * y);
		}
	};
	while (true) {
		skip();
		if (i >= n)
			break;
		if (std::isalpha((unsigned char)d[i]))
			cmd = d[i++];
		else if (!cmd)
			break;
		bool rel = std::islower((unsigned char)cmd);
		double ox = rel ? cx : 0, oy = rel ? cy : 0, a[7];
		switch (std::toupper((unsigned char)cmd)) {
		case 'M':
			if (!num(a[0]) || !num(a[1]))
				return poly;
			cx = sx = a[0] + ox;
			cy = sy = a[1] + oy;
			poly.point(cx, cy, true);
			cmd = rel ? 'l' : 'L';
			break;
		case 'L':
			if (!num(a[0]) || !num(a[1]))
				return poly;
			cx = a[0] + ox;
			cy = a[1] + oy;
			poly.point(cx, cy);
			break;
		case 'H':
			if (!num(a[0]))
				return poly;
			cx = a[0] + ox;
			poly.point(cx, cy);
			break;
		case 'V':
			if (!num(a[0]))
				return poly;
			cy = a[0] + oy;
			poly.point(cx, cy);
			break;
		case 'C':
		case 'S': {
			bool s = std::toupper((unsigned char)cmd) == 'S';
			int k = s ? 4 : 6;
			for (int j = 0; j < k; j++)
				if (!num(a[j]))
					return poly;
			double x1 = cx, y1 = cy;
			if (s && (prev == 'C' || prev == 'S')) {
				x1 = 2 * cx - qx;
				y1 = 2 * cy - qy;
			}
			if (!s) {
				x1 = a[0] + ox;
				y1 = a[1] + oy;
			}
			double x2 = a[k - 4] + ox, y2 = a[k - 3] + oy, x = a[k - 2] + ox, y = a[k - 1] + oy;
			cubic(x1, y1, x2, y2, x, y);
			qx = x2;
			qy = y2;
			cx = x;
			cy = y;
			break;
		}
		case 'Q':
		case 'T': {
			bool t = std::toupper((unsigned char)cmd) == 'T';
			int k = t ? 2 : 4;
			for (int j = 0; j < k; j++)
				if (!num(a[j]))
					return poly;
			double x1 = cx, y1 = cy;
			if (t && (prev == 'Q' || prev == 'T')) {
				x1 = 2 * cx - qx;
				y1 = 2 * cy - qy;
			}
			if (!t) {
				x1 = a[0] + ox;
				y1 = a[1] + oy;
			}
			double x = a[k - 2] + ox, y = a[k - 1] + oy;
			cubic(cx + 2.0 / 3 * (x1 - cx), cy + 2.0 / 3 * (y1 - cy), x + 2.0 / 3 * (x1 - x),
			      y + 2.0 / 3 * (y1 - y), x, y);
			qx = x1;
			qy = y1;
			cx = x;
			cy = y;
			break;
		}
		case 'A': {
			if (!num(a[0]) || !num(a[1]) || !num(a[2]) || !flag(a[3]) || !flag(a[4]) || !num(a[5]) ||
			    !num(a[6]))
				return poly;
			double x = a[5] + ox, y = a[6] + oy, rx = std::abs(a[0]), ry = std::abs(a[1]);
			double phi = a[2] * std::numbers::pi / 180, cp = std::cos(phi), sp = std::sin(phi);
			double dx = (cx - x) / 2, dy = (cy - y) / 2, x1 = cp * dx + sp * dy, y1 = -sp * dx + cp * dy;
			if (rx == 0 || ry == 0) {
				poly.point(x, y);
			} else {
				double lam = x1 * x1 / (rx * rx) + y1 * y1 / (ry * ry);
				if (lam > 1) {
					rx *= std::sqrt(lam);
					ry *= std::sqrt(lam);
				}
				double num_ = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1;
				double co = std::sqrt(std::max(0.0, num_ / (rx * rx * y1 * y1 + ry * ry * x1 * x1)));
				if (a[3] == a[4])
					co = -co;
				double ccx = co * rx * y1 / ry, ccy = -co * ry * x1 / rx;
				double mx = cp * ccx - sp * ccy + (cx + x) / 2, my = sp * ccx + cp * ccy + (cy + y) / 2;
				double t1 = std::atan2((y1 - ccy) / ry, (x1 - ccx) / rx);
				double dt = std::atan2((-y1 - ccy) / ry, (-x1 - ccx) / rx) - t1;
				if (a[4] && dt < 0)
					dt += 2 * std::numbers::pi;
				if (!a[4] && dt > 0)
					dt -= 2 * std::numbers::pi;
				for (int k = 1; k <= 24; k++) {
					double t = t1 + dt * k / 24;
					poly.point(mx + rx * std::cos(t) * cp - ry * std::sin(t) * sp,
						   my + rx * std::cos(t) * sp + ry * std::sin(t) * cp);
				}
			}
			cx = x;
			cy = y;
			break;
		}
		case 'Z':
			cx = sx;
			cy = sy;
			poly.point(cx, cy);
			break;
		default:
			return poly;
		}
		prev = (char)std::toupper((unsigned char)cmd);
	}
	return poly;
}

/* ------------------------------------------------------------------- css -- */

static std::vector<std::string> split(const std::string &s, char sep)
{
	std::vector<std::string> out;
	int depth = 0;
	std::string cur;
	for (char c : s) {
		depth += c == '(' ? 1 : c == ')' ? -1 : 0;
		if (c == sep && depth == 0) {
			if (!trim(cur).empty())
				out.push_back(trim(cur));
			cur.clear();
		} else {
			cur += c;
		}
	}
	if (!trim(cur).empty())
		out.push_back(trim(cur));
	return out;
}

static Decls parse_decls(const std::string &block)
{
	Decls out;
	for (auto &d : split(block, ';')) {
		size_t c = d.find(':');
		if (c == std::string::npos)
			continue;
		std::string v = trim(d.substr(c + 1));
		if (size_t imp = v.find("!important"); imp != std::string::npos)
			v = trim(v.substr(0, imp));
		std::string k = trim(d.substr(0, c));
		std::transform(k.begin(), k.end(), k.begin(), ::tolower);
		out.emplace_back(k, v);
	}
	return out;
}

static double parse_css_time(const std::string &s)
{
	double v = strtod(s.c_str(), nullptr);
	return s.ends_with("ms") ? v / 1000 : v;
}

static bool is_css_time(const std::string &s)
{
	return !s.empty() && (std::isdigit((unsigned char)s[0]) || s[0] == '.' || s[0] == '-') &&
	       (s.ends_with("s") || s.ends_with("ms"));
}

static double parse_angle(const std::string &s)
{
	double v = strtod(s.c_str(), nullptr);
	if (s.ends_with("grad"))
		return v * 0.9;
	if (s.ends_with("rad"))
		return v * 180 / std::numbers::pi;
	if (s.ends_with("turn"))
		return v * 360;
	return v;
}

// CSS transform function list -> SVG transform attribute syntax.
static std::string css_transform(const std::string &css)
{
	if (css == "none" || css.empty())
		return "";
	std::string out;
	size_t i = 0;
	while (i < css.size()) {
		size_t open = css.find('(', i), close = css.find(')', open);
		if (open == std::string::npos || close == std::string::npos)
			break;
		std::string fn = trim(css.substr(i, open - i));
		std::vector<std::string> args = split(css.substr(open + 1, close - open - 1), ',');
		if (args.size() == 1 && args[0].find(' ') != std::string::npos) {
			std::istringstream ss(args[0]);
			args.clear();
			for (std::string a; ss >> a;)
				args.push_back(a);
		}
		auto L = [&](size_t k, const char *def = "0") {
			return fmt(strtod(k < args.size() ? args[k].c_str() : def, nullptr));
		};
		auto A = [&](size_t k) {
			return fmt(k < args.size() ? parse_angle(args[k]) : 0);
		};
		std::string t;
		if (fn == "translate" || fn == "translate3d")
			t = "translate(" + L(0) + " " + L(1) + ")";
		else if (fn == "translateX")
			t = "translate(" + L(0) + " 0)";
		else if (fn == "translateY")
			t = "translate(0 " + L(0) + ")";
		else if (fn == "scale" || fn == "scale3d")
			t = "scale(" + L(0, "1") + " " + (args.size() > 1 ? L(1) : L(0, "1")) + ")";
		else if (fn == "scaleX")
			t = "scale(" + L(0, "1") + " 1)";
		else if (fn == "scaleY")
			t = "scale(1 " + L(0, "1") + ")";
		else if (fn == "rotate" || fn == "rotateZ")
			t = "rotate(" + A(0) + ")";
		else if (fn == "skewX" || fn == "skew")
			t = "skewX(" + A(0) + ")" + (fn == "skew" && args.size() > 1 ? " skewY(" + A(1) + ")" : "");
		else if (fn == "skewY")
			t = "skewY(" + A(0) + ")";
		else if (fn == "matrix")
			t = "matrix(" + L(0) + " " + L(1) + " " + L(2) + " " + L(3) + " " + L(4) + " " + L(5) + ")";
		if (!t.empty())
			out += (out.empty() ? "" : " ") + t;
		i = close + 1;
	}
	return out;
}

struct Keyframe {
	double offset;
	std::map<std::string, std::string> props;
	std::optional<Easing> easing;
};

struct Stylesheet {
	std::map<std::string, std::vector<Keyframe>> keyframes;
	std::vector<std::pair<std::string, Decls>> rules; // selector -> animation-related declarations
};

static bool animation_related(const std::string &k)
{
	return k.starts_with("animation") || k == "transform-origin" || k == "transform-box";
}

// Parses @keyframes and animation-related rules out of css; returns the css with @keyframes removed.
static std::string parse_stylesheet(std::string css, Stylesheet &sheet)
{
	for (size_t c; (c = css.find("/*")) != std::string::npos;) {
		size_t e = css.find("*/", c + 2);
		css.erase(c, e == std::string::npos ? std::string::npos : e + 2 - c);
	}
	auto block_end = [&](size_t open) {
		int depth = 0;
		for (size_t i = open; i < css.size(); i++) {
			depth += css[i] == '{' ? 1 : css[i] == '}' ? -1 : 0;
			if (depth == 0)
				return i;
		}
		return css.size();
	};
	std::string kept;
	size_t i = 0;
	while (i < css.size()) {
		size_t open = css.find('{', i);
		if (open == std::string::npos)
			break;
		size_t close = block_end(open);
		std::string prelude = trim(css.substr(i, open - i));
		std::string body = css.substr(open + 1, std::max(close, open + 1) - open - 1);
		if (prelude.starts_with("@keyframes") || prelude.starts_with("@-webkit-keyframes")) {
			std::string name = trim(prelude.substr(prelude.find(' ')));
			auto &frames = sheet.keyframes[name];
			frames.clear();
			for (size_t j = 0; j < body.size();) {
				size_t o = body.find('{', j), c = body.find('}', o);
				if (o == std::string::npos || c == std::string::npos)
					break;
				Decls d = parse_decls(body.substr(o + 1, c - o - 1));
				for (auto &sel : split(body.substr(j, o - j), ',')) {
					Keyframe kf{sel == "from" ? 0.0
						    : sel == "to" ? 1.0
								  : strtod(sel.c_str(), nullptr) / 100};
					for (auto &[k, v] : d) {
						if (k == "animation-timing-function")
							kf.easing = Easing::parse(v);
						else
							kf.props[k] = k == "transform" ? css_transform(v) : v;
					}
					frames.push_back(kf);
				}
				j = c + 1;
			}
			std::stable_sort(frames.begin(), frames.end(),
					 [](auto &a, auto &b) { return a.offset < b.offset; });
		} else {
			if (!prelude.empty() && prelude[0] != '@') {
				Decls d;
				for (auto &kv : parse_decls(body))
					if (animation_related(kv.first))
						d.push_back(kv);
				if (!d.empty())
					sheet.rules.emplace_back(prelude, d);
			}
			kept += css.substr(i, close + 1 - i);
		}
		i = close + 1;
	}
	return kept;
}

struct CssSpec {
	std::string name;
	double dur = 0, delay = 0, iters = 1;
	int dir = 0; // 0 normal, 1 reverse, 2 alternate, 3 alternate-reverse
	bool fwd = false, bwd = false;
	Easing easing = Easing::parse("ease");
};

static std::vector<CssSpec> parse_animations(const std::map<std::string, std::string> &p)
{
	std::vector<CssSpec> out;
	auto get = [&](const char *k) {
		return p.contains(k) ? split(p.at(k), ',') : std::vector<std::string>{};
	};
	auto dirs =
		std::map<std::string, int>{{"normal", 0}, {"reverse", 1}, {"alternate", 2}, {"alternate-reverse", 3}};
	auto apply_fill = [](CssSpec &a, const std::string &v) {
		a.fwd = v == "forwards" || v == "both";
		a.bwd = v == "backwards" || v == "both";
	};
	if (p.contains("animation")) {
		for (auto &item : split(p.at("animation"), ',')) {
			CssSpec a;
			int times = 0;
			for (auto &t : split(item, ' ')) {
				if (is_css_time(t))
					(times++ == 0 ? a.dur : a.delay) = parse_css_time(t);
				else if (t == "infinite")
					a.iters = INF;
				else if (std::isdigit((unsigned char)t[0]) || t[0] == '.')
					a.iters = strtod(t.c_str(), nullptr);
				else if (dirs.contains(t))
					a.dir = dirs[t];
				else if (t == "forwards" || t == "backwards" || t == "both" || t == "none")
					apply_fill(a, t);
				else if (t == "running" || t == "paused")
					;
				else if (t.starts_with("cubic-bezier") || t.starts_with("steps") ||
					 t.starts_with("ease") || t == "linear" || t.starts_with("step-"))
					a.easing = Easing::parse(t);
				else
					a.name = t;
			}
			out.push_back(a);
		}
	}
	auto names = get("animation-name");
	if (!names.empty()) {
		out.resize(names.size());
		for (size_t i = 0; i < names.size(); i++)
			out[i].name = names[i];
	}
	auto each = [&](const char *k, auto fn) {
		auto v = get(k);
		for (size_t i = 0; i < out.size() && !v.empty(); i++)
			fn(out[i], v[i % v.size()]);
	};
	each("animation-duration", [](CssSpec &a, auto &v) { a.dur = parse_css_time(v); });
	each("animation-delay", [](CssSpec &a, auto &v) { a.delay = parse_css_time(v); });
	each("animation-iteration-count",
	     [](CssSpec &a, auto &v) { a.iters = v == "infinite" ? INF : strtod(v.c_str(), nullptr); });
	each("animation-direction", [&](CssSpec &a, auto &v) { a.dir = dirs.contains(v) ? dirs[v] : 0; });
	each("animation-fill-mode", apply_fill);
	each("animation-timing-function", [](CssSpec &a, auto &v) { a.easing = Easing::parse(v); });
	std::erase_if(out, [](auto &a) { return a.name.empty() || a.name == "none"; });
	return out;
}

/* ------------------------------------------------------------------ smil -- */

struct TimeRef {
	std::string ref; // empty: absolute
	int anim = -1;
	bool end = false;
	double offset = 0;
};

static std::optional<double> parse_clock(std::string s)
{
	s = trim(s);
	if (s.empty())
		return 0.0;
	if (s.find(':') != std::string::npos) {
		double total = 0;
		for (auto &part : split(s, ':'))
			total = total * 60 + strtod(part.c_str(), nullptr);
		return total;
	}
	char *end;
	double v = strtod(s.c_str(), &end);
	if (end == s.c_str())
		return std::nullopt;
	std::string unit = trim(end);
	if (unit.empty() || unit == "s")
		return v;
	if (unit == "ms")
		return v / 1000;
	if (unit == "min")
		return v * 60;
	if (unit == "h")
		return v * 3600;
	return std::nullopt;
}

static std::vector<TimeRef> parse_times(const std::string &attr)
{
	std::vector<TimeRef> out;
	for (auto &item : split(attr, ';')) {
		TimeRef r;
		if (auto v = parse_clock(item)) {
			r.offset = *v;
			out.push_back(r);
			continue;
		}
		// Syncbase "id.begin+1s" / "id.end-0.5s"; events, indefinite, wallclock never resolve on a stream.
		size_t p = item.rfind(".begin");
		r.end = p == std::string::npos;
		if (r.end)
			p = item.rfind(".end");
		if (p == std::string::npos)
			continue;
		r.ref = trim(item.substr(0, p));
		std::string rest = trim(item.substr(p + (r.end ? 4 : 6)));
		if (!rest.empty()) {
			auto off = parse_clock(rest.substr(1));
			if (!off || (rest[0] != '+' && rest[0] != '-'))
				continue;
			r.offset = (rest[0] == '-' ? -1 : 1) * *off;
		}
		out.push_back(r);
	}
	return out;
}

struct Smil {
	enum Kind { Animate, Set, Transform, Motion } kind = Animate;
	std::string id, target, attr, ttype;
	std::vector<Value> values;
	std::vector<double> key_times, key_points;
	std::vector<Bezier> splines;
	enum Calc { Discrete, Linear, Paced, Spline } calc = Linear;
	double dur = INF, repeat_count = NAN, repeat_dur = NAN;
	std::vector<TimeRef> begins, ends;
	bool freeze = false, additive = false, accumulate = false, to_anim = false;
	Poly path;
	int rotate = 0; // 0 fixed angle, 1 auto, 2 auto-reverse
	double rotate_angle = 0;
	int order = 0;
	// runtime
	double b = NAN, e = NAN;
	bool active = false;
	std::multiset<double> pending;

	double active_duration() const
	{
		double rc = std::isnan(repeat_count) ? INF : repeat_count * dur;
		double rd = std::isnan(repeat_dur) ? INF : repeat_dur;
		return std::isnan(repeat_count) && std::isnan(repeat_dur) ? dur : std::min(rc, rd);
	}
};

/* ------------------------------------------------------------------ state -- */

struct CssAnim {
	CssSpec spec;
	const std::vector<Keyframe> *frames;
	std::string target;
	double ox = 0, oy = 0; // transform origin
	double base_delay = 0; // delay as authored, before retime()
};

struct Channel {
	lunasvg::Element el;
	std::string attr, base, last;
	std::vector<int> smil;
	std::vector<int> css;
};

struct Animator::State {
	Stylesheet sheet;
	std::vector<std::pair<std::string, Decls>> inline_rules; // element id -> declarations
	std::vector<Smil> smil;
	std::vector<CssAnim> css;
	std::map<std::pair<std::string, std::string>, Channel> channels;
	double now = -INF;
	double total = 0;

	void reset()
	{
		now = -INF;
		for (auto &a : smil) {
			a.b = a.e = NAN;
			a.active = false;
			a.pending.clear();
			for (auto &r : a.begins)
				if (r.anim < 0)
					a.pending.insert(r.offset);
		}
	}

	void fire(int src, bool end, double t)
	{
		for (auto &a : smil) {
			for (auto &r : a.begins)
				if (r.anim == src && r.end == end)
					a.pending.insert(t + r.offset);
			for (auto &r : a.ends)
				if (r.anim == src && r.end == end && a.active && t + r.offset >= a.b)
					a.e = std::min(a.e, t + r.offset);
		}
	}

	void advance(double t)
	{
		if (t < now)
			reset();
		for (int guard = 0; guard < 100000; guard++) {
			int best = -1;
			bool best_end = false;
			double bt = INF;
			for (int i = 0; i < (int)smil.size(); i++) {
				auto &a = smil[i];
				if (a.active && a.e <= t && (a.e < bt || (a.e == bt && !best_end))) {
					best = i;
					bt = a.e;
					best_end = true;
				}
				if (!a.pending.empty() && *a.pending.begin() <= t && *a.pending.begin() < bt) {
					best = i;
					bt = *a.pending.begin();
					best_end = false;
				}
			}
			if (best < 0)
				break;
			auto &a = smil[best];
			if (best_end) {
				a.active = false;
				fire(best, true, a.e);
			} else {
				a.pending.erase(a.pending.begin());
				a.b = bt;
				a.e = bt + a.active_duration();
				for (auto &r : a.ends)
					if (r.anim < 0 && r.offset >= bt)
						a.e = std::min(a.e, r.offset);
				a.active = true;
				fire(best, false, bt);
			}
		}
		now = t;
	}

	// Static estimate of one playback length; INF when anything repeats forever or loops via syncbase.
	double estimate()
	{
		double total = 0;
		bool loops = false;
		std::vector<int> state(smil.size(), 0);
		std::vector<double> begin(smil.size(), INF);
		std::function<double(int)> resolve = [&](int i) -> double {
			if (state[i] == 1) {
				loops = true; // syncbase cycle => plays forever
				return INF;
			}
			if (state[i] == 2)
				return begin[i];
			state[i] = 1;
			double b = INF;
			for (auto &r : smil[i].begins) {
				if (r.anim < 0)
					b = std::min(b, r.offset);
				else {
					double rb = resolve(r.anim);
					b = std::min(b, (r.end ? rb + smil[r.anim].active_duration() : rb) + r.offset);
				}
			}
			state[i] = 2;
			return begin[i] = b;
		};
		for (int i = 0; i < (int)smil.size(); i++)
			if (double b = resolve(i); std::isfinite(b))
				total = std::max(total, b + smil[i].active_duration());
		if (loops)
			return INF;
		for (auto &c : css)
			total = std::max(total, c.spec.delay + c.spec.dur * c.spec.iters);
		return total;
	}

	std::optional<Value> eval_smil(Smil &a, double t, const Value &under, double &angle)
	{
		if (std::isnan(a.b) || a.b > t)
			return std::nullopt;
		bool frozen = !(a.active && t < a.e);
		if (frozen && !a.freeze)
			return std::nullopt;
		double local = (frozen ? a.e : t) - a.b, iter = 0, p = 0;
		if (std::isfinite(a.dur) && a.dur > 0) {
			iter = std::floor(local / a.dur);
			p = (local - iter * a.dur) / a.dur;
			if (frozen && p < 1e-9 && iter > 0) {
				iter -= 1;
				p = 1;
			}
		}
		std::vector<Value> vals = a.values;
		if (a.to_anim && !vals.empty())
			vals.insert(vals.begin(), under);
		if (a.kind == Smil::Set || vals.empty())
			return vals.empty() ? std::nullopt : std::optional<Value>(vals.back());

		if (a.kind == Smil::Motion) {
			double frac = p;
			if (!a.key_points.empty() && a.key_points.size() == a.key_times.size()) {
				size_t s = 0;
				while (s + 2 < a.key_times.size() && p > a.key_times[s + 1])
					s++;
				double span = a.key_times[s + 1] - a.key_times[s];
				frac = a.key_points[s] + (a.key_points[s + 1] - a.key_points[s]) *
								 (span > 0 ? (p - a.key_times[s]) / span : 1);
			}
			double x, y;
			a.path.at(frac * a.path.total(), x, y, angle);
			angle = a.rotate == 0 ? a.rotate_angle : a.rotate == 2 ? angle + 180 : angle;
			return parse_value(fmt(x) + " " + fmt(y));
		}

		size_t n = vals.size(), seg = 0;
		std::vector<double> kt = a.key_times;
		if (kt.size() != n || a.calc == Smil::Paced) {
			kt.assign(n, 0);
			double sum = 0;
			std::vector<double> d(n, 0);
			for (size_t i = 1; i < n && a.calc == Smil::Paced; i++)
				sum += d[i] = distance(vals[i - 1], vals[i]);
			for (size_t i = 1; i < n; i++)
				kt[i] = a.calc == Smil::Paced && sum > 0
						? kt[i - 1] + d[i] / sum
						: (a.calc == Smil::Discrete ? double(i) / n : double(i) / (n - 1));
		}
		Value v;
		if (a.calc == Smil::Discrete || n == 1) {
			while (seg + 1 < n && kt[seg + 1] <= p)
				seg++;
			v = vals[seg];
		} else {
			while (seg + 2 < n && p > kt[seg + 1])
				seg++;
			double span = kt[seg + 1] - kt[seg],
			       f = span > 0 ? std::clamp((p - kt[seg]) / span, 0.0, 1.0) : 1;
			if (a.calc == Smil::Spline && seg < a.splines.size())
				f = a.splines[seg](f);
			v = lerp(vals[seg], vals[seg + 1], f);
		}
		if (a.accumulate && !a.to_anim && iter > 0)
			v = add(v, vals.back(), iter);
		return v;
	}

	std::optional<Value> eval_css(CssAnim &c, const std::string &prop, double t, const Value &base)
	{
		auto &s = c.spec;
		double local = t - s.delay, iter = 0, p = 0;
		if (local < 0) {
			if (!s.bwd)
				return std::nullopt;
		} else if (local >= s.dur * s.iters) {
			if (!s.fwd)
				return std::nullopt;
			iter = std::ceil(s.iters) - 1;
			p = s.iters - iter;
		} else if (s.dur > 0) {
			iter = std::floor(local / s.dur);
			p = local / s.dur - iter;
		}
		bool odd = std::fmod(iter, 2) >= 1;
		if (s.dir == 1 || (s.dir == 2 && odd) || (s.dir == 3 && !odd))
			p = 1 - p;

		std::vector<std::pair<double, const Keyframe *>> stops;
		for (auto &kf : *c.frames)
			if (kf.props.contains(prop))
				stops.emplace_back(kf.offset, &kf);
		if (stops.empty())
			return std::nullopt;
		auto value_of = [&](const Keyframe *kf) {
			return kf ? parse_value(kf->props.at(prop)) : base;
		};
		if (stops.front().first > 0)
			stops.insert(stops.begin(), {0.0, nullptr});
		if (stops.back().first < 1)
			stops.emplace_back(1.0, nullptr);
		size_t i = 0;
		while (i + 2 < stops.size() && p > stops[i + 1].first)
			i++;
		double span = stops[i + 1].first - stops[i].first;
		double f = span > 0 ? std::clamp((p - stops[i].first) / span, 0.0, 1.0) : 1;
		const Keyframe *kf = stops[i].second;
		f = (kf && kf->easing ? *kf->easing : s.easing)(f);
		Value a = value_of(stops[i].second), b = value_of(stops[i + 1].second);
		if (prop == "transform") {
			if (a.nums.empty() && !b.nums.empty() && trim(str(a)).empty())
				a = identity_like(b);
			if (b.nums.empty() && !a.nums.empty() && trim(str(b)).empty())
				b = identity_like(a);
		}
		return lerp(a, b, f);
	}
};

/* -------------------------------------------------------------- Animator -- */

Animator::Animator() : s(std::make_unique<State>()) {}
Animator::~Animator() = default;

static const std::map<std::string, std::string> defaults = {
	{"opacity", "1"},           {"fill-opacity", "1"}, {"stroke-opacity", "1"}, {"stroke-width", "1"},
	{"stroke-dashoffset", "0"}, {"fill", "black"},     {"stroke", "none"},      {"stop-opacity", "1"},
};

void Animator::collect(pugi::xml_node root)
{
	int next_id = 0;
	std::vector<pugi::xml_node> remove;
	std::function<void(pugi::xml_node)> walk = [&](pugi::xml_node n) {
		if (n.type() != pugi::node_element)
			return;
		if (!n.attribute("id"))
			n.append_attribute("id") = ("__v" + std::to_string(next_id++)).c_str();
		std::string name = n.name();
		if (name == "style") {
			std::string css;
			for (auto c : n.children())
				css += c.value();
			css = parse_stylesheet(css, s->sheet);
			while (n.first_child())
				n.remove_child(n.first_child());
			n.append_child(pugi::node_pcdata).set_value(css.c_str());
		}
		if (auto st = n.attribute("style")) {
			Decls d;
			for (auto &kv : parse_decls(st.value()))
				if (animation_related(kv.first))
					d.push_back(kv);
			if (!d.empty())
				s->inline_rules.emplace_back(n.attribute("id").value(), d);
		}
		static const std::map<std::string, Smil::Kind> kinds = {{"animate", Smil::Animate},
									{"animateColor", Smil::Animate},
									{"set", Smil::Set},
									{"animateTransform", Smil::Transform},
									{"animateMotion", Smil::Motion}};
		if (auto k = kinds.find(name); k != kinds.end()) {
			Smil a;
			a.kind = k->second;
			a.order = (int)s->smil.size();
			a.id = n.attribute("id").value();
			std::string href = n.attribute("href") ? n.attribute("href").value()
							       : n.attribute("xlink:href").value();
			a.target = href.starts_with("#") ? href.substr(1) : n.parent().attribute("id").value();
			a.attr = a.kind == Smil::Transform || a.kind == Smil::Motion
					 ? "transform"
					 : n.attribute("attributeName").value();
			a.ttype = n.attribute("type").as_string("translate");
			auto attr = [&](const char *k) {
				return std::string(n.attribute(k).value());
			};
			auto clock = [&](const char *k, double def) {
				std::string v = trim(attr(k));
				if (v == "indefinite")
					return INF;
				auto c = v.empty() ? std::nullopt : parse_clock(v);
				return c ? *c : def;
			};
			a.dur = clock("dur", INF);
			if (a.dur <= 0)
				a.dur = INF;
			if (auto rc = trim(attr("repeatCount")); !rc.empty())
				a.repeat_count = rc == "indefinite" ? INF : strtod(rc.c_str(), nullptr);
			if (!attr("repeatDur").empty())
				a.repeat_dur = clock("repeatDur", NAN);
			a.begins = parse_times(n.attribute("begin") ? attr("begin") : "0");
			a.ends = parse_times(attr("end"));
			a.freeze = attr("fill") == "freeze";
			a.additive = attr("additive") == "sum";
			a.accumulate = attr("accumulate") == "sum";
			std::string calc = attr("calcMode");
			a.calc = calc == "discrete"       ? Smil::Discrete
				 : calc == "paced"        ? Smil::Paced
				 : calc == "spline"       ? Smil::Spline
				 : a.kind == Smil::Motion ? Smil::Paced
							  : Smil::Linear;
			for (auto &v : split(attr("keyTimes"), ';'))
				a.key_times.push_back(strtod(v.c_str(), nullptr));
			for (auto &v : split(attr("keyPoints"), ';'))
				a.key_points.push_back(strtod(v.c_str(), nullptr));
			for (auto &v : split(attr("keySplines"), ';')) {
				Value sv = parse_value(v);
				if (sv.nums.size() == 4)
					a.splines.push_back({sv.nums[0], sv.nums[1], sv.nums[2], sv.nums[3]});
			}
			if (n.attribute("values")) {
				for (auto &v : split(attr("values"), ';'))
					a.values.push_back(parse_value(v));
			} else if (a.kind == Smil::Set) {
				a.values.push_back(parse_value(attr("to")));
			} else {
				bool from = n.attribute("from"), to = n.attribute("to"), by = n.attribute("by");
				Value fv = parse_value(attr("from")), tv = parse_value(attr("to")),
				      bv = parse_value(attr("by"));
				if (from)
					a.values = {fv, to ? tv : add(fv, bv)};
				else if (to) {
					a.values = {tv};
					a.to_anim = true;
					a.additive = false;
				} else if (by) {
					Value zero = bv;
					std::fill(zero.nums.begin(), zero.nums.end(), 0);
					a.values = {zero, bv};
					a.additive = true;
				}
			}
			if (a.kind == Smil::Motion) {
				std::string d = attr("path");
				for (auto mp : n.children("mpath")) {
					std::string ref = mp.attribute("href") ? mp.attribute("href").value()
									       : mp.attribute("xlink:href").value();
					auto target = root.find_node([&](pugi::xml_node x) {
						return ref.size() > 1 && ref.substr(1) == x.attribute("id").value();
					});
					d = target.attribute("d").value();
				}
				if (d.empty()) {
					d = a.to_anim ? "M 0 0" : "";
					for (auto &v : a.values)
						d += (d.empty() ? "M " : " L ") + str(v);
				}
				a.path = flatten_path(d);
				a.values = {parse_value("0 0")};
				std::string rot = attr("rotate");
				a.rotate = rot == "auto" ? 1 : rot == "auto-reverse" ? 2 : 0;
				a.rotate_angle = strtod(rot.c_str(), nullptr);
				a.attr = "__motion";
			}
			s->smil.push_back(std::move(a));
			remove.push_back(n);
			return;
		}
		for (auto c : n.children())
			walk(c);
	};
	walk(root);
	for (auto n : remove)
		n.parent().remove_child(n);

	std::map<std::string, int> ids;
	for (int i = 0; i < (int)s->smil.size(); i++)
		ids[s->smil[i].id] = i;
	for (auto &a : s->smil)
		for (auto *list : {&a.begins, &a.ends})
			for (auto &r : *list)
				if (!r.ref.empty())
					r.anim = ids.contains(r.ref) ? ids[r.ref] : -2;
}

void Animator::bind(lunasvg::Document &doc)
{
	// Cascade animation-related declarations per element id.
	std::map<std::string, std::map<std::string, std::string>> props;
	std::vector<std::string> order;
	auto merge = [&](const std::string &id, const Decls &d) {
		if (!props.contains(id))
			order.push_back(id);
		for (auto &[k, v] : d)
			props[id][k] = v;
	};
	for (auto &[sel, d] : s->sheet.rules)
		for (auto &el : doc.querySelectorAll(sel))
			merge(el.getAttribute("id"), d);
	for (auto &[id, d] : s->inline_rules)
		merge(id, d);

	auto channel = [&](const std::string &id, const std::string &attr) -> Channel * {
		auto key = std::make_pair(id, attr);
		if (auto it = s->channels.find(key); it != s->channels.end())
			return &it->second;
		lunasvg::Element el = doc.getElementById(id);
		if (el.isNull())
			return nullptr;
		Channel &c = s->channels[key];
		c.el = el;
		c.attr = attr;
		c.base = el.getAttribute(attr == "__motion" ? "transform" : attr);
		if (c.base.empty() && defaults.contains(attr))
			c.base = defaults.at(attr);
		c.last = c.base;
		return &c;
	};

	Value vb = parse_value(doc.documentElement().getAttribute("viewBox"));
	for (auto &id : order) {
		auto &p = props[id];
		for (auto &spec : parse_animations(p)) {
			auto kf = s->sheet.keyframes.find(spec.name);
			lunasvg::Element el = doc.getElementById(id);
			if (kf == s->sheet.keyframes.end() || el.isNull())
				continue;
			CssAnim a{spec, &kf->second, id};
			a.base_delay = spec.delay;
			// transform-origin relative to fill-box (element bbox) or view-box.
			bool fill_box = p.contains("transform-box") && p["transform-box"] != "view-box";
			auto bb = el.getBoundingBox();
			double bx = fill_box ? bb.x : (vb.nums.size() == 4 ? vb.nums[0] : 0);
			double by = fill_box ? bb.y : (vb.nums.size() == 4 ? vb.nums[1] : 0);
			double bw = fill_box ? bb.w : (vb.nums.size() == 4 ? vb.nums[2] : doc.width());
			double bh = fill_box ? bb.h : (vb.nums.size() == 4 ? vb.nums[3] : doc.height());
			std::vector<std::string> o;
			std::istringstream ss(p.contains("transform-origin") ? p["transform-origin"] : "0 0");
			for (std::string t; ss >> t;)
				o.push_back(t);
			if (o.size() == 1)
				o.push_back(o[0] == "top" || o[0] == "bottom" ? o[0] : "center");
			if (o[0] == "top" || o[0] == "bottom")
				std::swap(o[0], o[1]);
			auto resolve = [](const std::string &t, double size) {
				if (t == "left" || t == "top")
					return 0.0;
				if (t == "center")
					return size / 2;
				if (t == "right" || t == "bottom")
					return size;
				double v = strtod(t.c_str(), nullptr);
				return t.ends_with("%") ? v / 100 * size : v;
			};
			a.ox = bx + resolve(o[0], bw);
			a.oy = by + resolve(o[1], bh);
			int idx = (int)s->css.size();
			s->css.push_back(a);
			std::set<std::string> names;
			for (auto &f : *a.frames)
				for (auto &kv : f.props)
					names.insert(kv.first);
			for (auto &name : names) {
				// Never paint where the document has no paint (e.g. color cycles over fill="none").
				if ((name == "fill" || name == "stroke") && el.getAttribute(name) == "none")
					continue;
				if (auto *c = channel(id, name))
					c->css.push_back(idx);
			}
		}
	}
	for (int i = 0; i < (int)s->smil.size(); i++)
		if (auto *c = channel(s->smil[i].target, s->smil[i].attr))
			c->smil.push_back(i);
	s->total = s->estimate();
	s->reset();
}

void Animator::apply(double t)
{
	s->advance(t);
	// Motion is computed first so it can be prefixed onto the element's transform.
	std::map<std::string, std::string> motion;
	for (auto &[key, c] : s->channels) {
		if (c.attr != "__motion")
			continue;
		std::vector<int> list = c.smil;
		std::stable_sort(list.begin(), list.end(), [&](int a, int b) { return s->smil[a].b < s->smil[b].b; });
		for (int i : list) {
			double angle = 0;
			if (auto v = s->eval_smil(s->smil[i], t, parse_value(""), angle))
				motion[key.first] = "translate(" + str(*v) + ") rotate(" + fmt(angle) + ")";
		}
	}
	for (auto &[key, c] : s->channels) {
		if (c.attr == "__motion")
			continue;
		std::vector<int> list = c.smil;
		std::stable_sort(list.begin(), list.end(), [&](int a, int b) {
			auto &x = s->smil[a], &y = s->smil[b];
			return std::make_tuple(std::isnan(x.b) ? INF : x.b, x.order) <
			       std::make_tuple(std::isnan(y.b) ? INF : y.b, y.order);
		});
		Value cur = parse_value(c.base);
		std::string transform = c.base;
		bool is_transform = c.attr == "transform";
		for (int i : list) {
			auto &a = s->smil[i];
			double angle;
			auto v = s->eval_smil(a, t, cur, angle);
			if (!v)
				continue;
			if (a.kind == Smil::Transform) {
				std::string fn = a.ttype + "(" + str(*v) + ")";
				transform = a.additive ? transform + " " + fn : fn;
				cur = parse_value(transform);
			} else {
				cur = a.additive && a.kind != Smil::Set ? add(cur, *v) : *v;
				transform = str(cur);
			}
		}
		std::string out = is_transform ? transform : str(cur);
		for (int i : c.css) {
			auto &a = s->css[i];
			if (auto v = s->eval_css(a, c.attr, t, parse_value(is_transform ? c.base : str(cur)))) {
				out = str(*v);
				if (is_transform && (a.ox != 0 || a.oy != 0))
					out = "translate(" + fmt(a.ox) + " " + fmt(a.oy) + ") " + out + " translate(" +
					      fmt(-a.ox) + " " + fmt(-a.oy) + ")";
			}
		}
		if (is_transform && motion.contains(key.first))
			out = motion[key.first] + " " + out;
		if (out != c.last) {
			c.el.setAttribute(c.attr, out);
			c.last = out;
		}
	}
	// Elements with motion but no other transform channel.
	for (auto &[key, c] : s->channels) {
		if (c.attr != "__motion" || s->channels.contains({key.first, "transform"}))
			continue;
		std::string out = motion.contains(key.first) ? motion[key.first] + " " + c.base : c.base;
		if (out != c.last) {
			c.el.setAttribute("transform", out);
			c.last = out;
		}
	}
}

void Animator::add_css(const std::string &css)
{
	parse_stylesheet(css, s->sheet);
}

void Animator::retime(std::string_view prefix, double start)
{
	for (auto &c : s->css)
		if (c.spec.name.starts_with(prefix))
			c.spec.delay = c.base_delay + start;
}

double path_length(const std::string &d)
{
	return flatten_path(d).total();
}

double ease(const std::string &easing, double x)
{
	return Easing::parse(easing)(x);
}

bool Animator::animated() const
{
	return !s->channels.empty();
}

double Animator::duration() const
{
	return std::isfinite(s->total) ? s->total : -1;
}

} // namespace vector::svg

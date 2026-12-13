#include "common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string_view>

namespace vector {

// CSS named colors, "name:rrggbb" pairs.
static constexpr std::string_view named_colors =
	" aliceblue:f0f8ff antiquewhite:faebd7 aqua:00ffff aquamarine:7fffd4 azure:f0ffff beige:f5f5dc bisque:ffe4c4 "
	"black:000000 blanchedalmond:ffebcd blue:0000ff blueviolet:8a2be2 brown:a52a2a burlywood:deb887 "
	"cadetblue:5f9ea0 chartreuse:7fff00 chocolate:d2691e coral:ff7f50 cornflowerblue:6495ed cornsilk:fff8dc "
	"crimson:dc143c cyan:00ffff darkblue:00008b darkcyan:008b8b darkgoldenrod:b8860b darkgray:a9a9a9 "
	"darkgreen:006400 darkgrey:a9a9a9 darkkhaki:bdb76b darkmagenta:8b008b darkolivegreen:556b2f "
	"darkorange:ff8c00 darkorchid:9932cc darkred:8b0000 darksalmon:e9967a darkseagreen:8fbc8f "
	"darkslateblue:483d8b darkslategray:2f4f4f darkslategrey:2f4f4f darkturquoise:00ced1 darkviolet:9400d3 "
	"deeppink:ff1493 deepskyblue:00bfff dimgray:696969 dimgrey:696969 dodgerblue:1e90ff firebrick:b22222 "
	"floralwhite:fffaf0 forestgreen:228b22 fuchsia:ff00ff gainsboro:dcdcdc ghostwhite:f8f8ff gold:ffd700 "
	"goldenrod:daa520 gray:808080 grey:808080 green:008000 greenyellow:adff2f honeydew:f0fff0 hotpink:ff69b4 "
	"indianred:cd5c5c indigo:4b0082 ivory:fffff0 khaki:f0e68c lavender:e6e6fa lavenderblush:fff0f5 "
	"lawngreen:7cfc00 lemonchiffon:fffacd lightblue:add8e6 lightcoral:f08080 lightcyan:e0ffff "
	"lightgoldenrodyellow:fafad2 lightgray:d3d3d3 lightgreen:90ee90 lightgrey:d3d3d3 lightpink:ffb6c1 "
	"lightsalmon:ffa07a lightseagreen:20b2aa lightskyblue:87cefa lightslategray:778899 lightslategrey:778899 "
	"lightsteelblue:b0c4de lightyellow:ffffe0 lime:00ff00 limegreen:32cd32 linen:faf0e6 magenta:ff00ff "
	"maroon:800000 mediumaquamarine:66cdaa mediumblue:0000cd mediumorchid:ba55d3 mediumpurple:9370db "
	"mediumseagreen:3cb371 mediumslateblue:7b68ee mediumspringgreen:00fa9a mediumturquoise:48d1cc "
	"mediumvioletred:c71585 midnightblue:191970 mintcream:f5fffa mistyrose:ffe4e1 moccasin:ffe4b5 "
	"navajowhite:ffdead navy:000080 oldlace:fdf5e6 olive:808000 olivedrab:6b8e23 orange:ffa500 "
	"orangered:ff4500 orchid:da70d6 palegoldenrod:eee8aa palegreen:98fb98 paleturquoise:afeeee "
	"palevioletred:db7093 papayawhip:ffefd5 peachpuff:ffdab9 peru:cd853f pink:ffc0cb plum:dda0dd "
	"powderblue:b0e0e6 purple:800080 rebeccapurple:663399 red:ff0000 rosybrown:bc8f8f royalblue:4169e1 "
	"saddlebrown:8b4513 salmon:fa8072 sandybrown:f4a460 seagreen:2e8b57 seashell:fff5ee sienna:a0522d "
	"silver:c0c0c0 skyblue:87ceeb slateblue:6a5acd slategray:708090 slategrey:708090 snow:fffafa "
	"springgreen:00ff7f steelblue:4682b4 tan:d2b48c teal:008080 thistle:d8bfd8 tomato:ff6347 "
	"turquoise:40e0d0 violet:ee82ee wheat:f5deb3 white:ffffff whitesmoke:f5f5f5 yellow:ffff00 "
	"yellowgreen:9acd32 ";

static int hexval(char c)
{
	return c >= '0' && c <= '9'   ? c - '0'
	       : c >= 'a' && c <= 'f' ? c - 'a' + 10
	       : c >= 'A' && c <= 'F' ? c - 'A' + 10
				      : -1;
}

static bool parse_hex(std::string_view h, RGBA &out)
{
	for (char c : h)
		if (hexval(c) < 0)
			return false;
	auto pair = [&](size_t i) {
		return uint8_t(hexval(h[i]) * 16 + hexval(h[i + 1]));
	};
	auto single = [&](size_t i) {
		return uint8_t(hexval(h[i]) * 17);
	};
	if (h.size() == 3 || h.size() == 4) {
		out = {single(0), single(1), single(2), h.size() == 4 ? single(3) : uint8_t(255)};
		return true;
	}
	if (h.size() == 6 || h.size() == 8) {
		out = {pair(0), pair(2), pair(4), h.size() == 8 ? pair(6) : uint8_t(255)};
		return true;
	}
	return false;
}

bool parse_color(std::string_view sv, RGBA &out)
{
	std::string s = trim(sv);
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
	if (s.empty())
		return false;
	if (s[0] == '#')
		return parse_hex(std::string_view(s).substr(1), out);
	if (s.starts_with("rgb")) {
		size_t open = s.find('('), close = s.rfind(')');
		if (open == std::string::npos || close == std::string::npos)
			return false;
		double v[4] = {0, 0, 0, 1};
		const char *p = s.c_str() + open + 1;
		for (int i = 0; i < 4; i++) {
			while (*p == ' ' || *p == ',' || *p == '/')
				p++;
			char *end;
			v[i] = strtod(p, &end);
			if (end == p) {
				if (i < 3)
					return false;
				break;
			}
			p = end;
			if (*p == '%') {
				v[i] = i < 3 ? v[i] * 2.55 : v[i] / 100.0;
				p++;
			}
		}
		auto c8 = [](double x) {
			return uint8_t(std::clamp(std::lround(x), 0l, 255l));
		};
		out = {c8(v[0]), c8(v[1]), c8(v[2]), c8(v[3] * 255)};
		return true;
	}
	if (s == "transparent") {
		out = {0, 0, 0, 0};
		return true;
	}
	size_t pos = named_colors.find(" " + s + ":");
	if (pos == std::string_view::npos)
		return false;
	return parse_hex(named_colors.substr(pos + s.size() + 2, 6), out);
}

} // namespace vector

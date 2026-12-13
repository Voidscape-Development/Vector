// SVG, Text and Shape sources. All three generate/load an SVG document and share one asynchronous
// rasterization pipeline: parsing, animation and rendering run on the worker pool, the graphics thread
// only uploads finished frames. Rasterization follows the scene item scale so output stays crisp.
#include "api.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace vector {

using svg::Paint;

enum Kind { SvgFile, Text, Shape };

struct Spec {
	std::string text, path;
	svg::Options opts;
	Paint post;
	float opacity = 1;
	uint32_t want_w = 0, want_h = 0;
	bool keep_aspect = true;

	void logical_size(float iw, float ih, float &w, float &h) const
	{
		w = iw;
		h = ih;
		if (iw <= 0 || ih <= 0)
			return;
		if (want_w && want_h) {
			w = float(want_w);
			h = float(want_h);
			if (keep_aspect) {
				float k = std::min(w / iw, h / ih);
				w = iw * k;
				h = ih * k;
			}
		} else if (want_w) {
			w = float(want_w);
			h = ih * w / iw;
		} else if (want_h) {
			h = float(want_h);
			w = iw * h / ih;
		}
	}
};

struct Info {
	std::mutex mutex;
	float iw = 0, ih = 0;
	std::vector<uint32_t> colors;
	double duration = 0;
	bool animated = false;
};

struct Worker {
	std::unique_ptr<svg::Model> model;
	uint64_t version = 0;
	double outro = svg::never; // outro start applied to the model
};

static std::string key(const std::string &prefix, const char *name)
{
	return prefix + "_" + name;
}

static Paint read_paint(obs_data_t *s, const std::string &pre)
{
	Paint p;
	p.mode = Paint::Mode(obs_data_get_int(s, key(pre, "mode").c_str()));
	p.c1 = from_obs(obs_data_get_int(s, key(pre, "color1").c_str()));
	p.c2 = from_obs(obs_data_get_int(s, key(pre, "color2").c_str()));
	p.angle = float(obs_data_get_double(s, key(pre, "angle").c_str()));
	return p;
}

static void paint_defaults(obs_data_t *s, const std::string &pre, int mode)
{
	obs_data_set_default_int(s, key(pre, "mode").c_str(), mode);
	obs_data_set_default_int(s, key(pre, "color1").c_str(), 0xFFFFFFFF);
	obs_data_set_default_int(s, key(pre, "color2").c_str(), 0xFFFF8000);
	obs_data_set_default_double(s, key(pre, "angle").c_str(), 90);
}

static void add_paint(obs_properties_t *p, const std::string &pre, const char *label, bool allow_original)
{
	auto *mode =
		obs_properties_add_list(p, key(pre, "mode").c_str(), label, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	if (allow_original)
		obs_property_list_add_int(mode, obs_module_text("Paint.Original"), Paint::None);
	obs_property_list_add_int(mode, obs_module_text("Paint.Solid"), Paint::Solid);
	obs_property_list_add_int(mode, obs_module_text("Paint.Linear"), Paint::Linear);
	obs_property_list_add_int(mode, obs_module_text("Paint.Radial"), Paint::Radial);
	obs_properties_add_color_alpha(p, key(pre, "color1").c_str(), obs_module_text("Paint.Color1"));
	obs_properties_add_color_alpha(p, key(pre, "color2").c_str(), obs_module_text("Paint.Color2"));
	obs_properties_add_float_slider(p, key(pre, "angle").c_str(), obs_module_text("Paint.Angle"), 0, 360, 1);
	obs_property_set_modified_callback(mode, [](obs_properties_t *props, obs_property_t *prop, obs_data_t *s) {
		std::string pre = obs_property_name(prop);
		pre.resize(pre.size() - 5); // strip "_mode"
		auto m = obs_data_get_int(s, obs_property_name(prop));
		obs_property_set_visible(obs_properties_get(props, key(pre, "color1").c_str()), m != Paint::None);
		obs_property_set_visible(obs_properties_get(props, key(pre, "color2").c_str()), m >= Paint::Linear);
		obs_property_set_visible(obs_properties_get(props, key(pre, "angle").c_str()), m == Paint::Linear);
		return true;
	});
}

static std::string num(double v)
{
	char buf[32];
	snprintf(buf, sizeof buf, "%.3f", v);
	return buf;
}

/* ---------------------------------------------------------------- source -- */

class SvgSource {
public:
	SvgSource(obs_source_t *src, Kind k)
		: source(src),
		  kind(k),
		  weak(obs_source_get_weak_source(src), obs_weak_source_release)
	{
		auto hotkey = [&](const char *name, const char *text, auto fn) {
			obs_hotkey_register_source(
				src, name, obs_module_text(text),
				[](void *d, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
					if (pressed)
						decltype(fn)()(static_cast<SvgSource *>(d));
				},
				this);
		};
		hotkey("Vector.PlayIntro", "PlayIntro", [](SvgSource *s) { s->restart(); });
		hotkey("Vector.PlayOutro", "PlayOutro", [](SvgSource *s) { s->play_outro(); });
		if (kind != SvgFile)
			return;
		hotkey("Vector.PlayPause", "PlayPause", [](SvgSource *s) {
			obs_source_media_play_pause(s->source, s->state() == OBS_MEDIA_STATE_PLAYING);
		});
		hotkey("Vector.Restart", "Restart", [](SvgSource *s) { obs_source_media_restart(s->source); });
		hotkey("Vector.Stop", "Stop", [](SvgSource *s) { obs_source_media_stop(s->source); });
	}

	void update(obs_data_t *s)
	{
		auto sp = std::make_shared<Spec>();
		auto &o = sp->opts;
		o.css = obs_data_get_string(s, "css");
		if (kind == SvgFile) {
			sp->path = obs_data_get_string(s, "file");
			sp->text = obs_data_get_string(s, "svg_text");
			sp->want_w = (uint32_t)obs_data_get_int(s, "width");
			sp->want_h = (uint32_t)obs_data_get_int(s, "height");
			sp->keep_aspect = obs_data_get_bool(s, "keep_aspect");
			sp->post = read_paint(s, "tint");
			sp->opacity = float(obs_data_get_double(s, "opacity") / 100);
			o.fill_opacity = float(obs_data_get_double(s, "fill_opacity") / 100);
			o.stroke_opacity = float(obs_data_get_double(s, "stroke_opacity") / 100);
			if (obs_data_get_bool(s, "use_current_color"))
				o.current_color = hex(from_obs(obs_data_get_int(s, "current_color")));
			obs_data_item_t *item = obs_data_first(s);
			for (; item; obs_data_item_next(&item)) {
				std::string name = obs_data_item_get_name(item);
				if (name.starts_with("remap_") && obs_data_item_has_user_value(item))
					o.remap[(uint32_t)strtoul(name.c_str() + 6, nullptr, 16)] =
						from_obs(obs_data_item_get_int(item));
			}
		} else if (kind == Text) {
			build_text(s, *sp);
		} else {
			build_shape(s, *sp);
		}
		o.timeline = read_timeline(s);
		o.keys = read_keyframes(s);
		{
			std::lock_guard lock(mutex);
			spec = sp;
			version++;
			loop = obs_data_get_bool(s, "loop");
			restart_on = (int)obs_data_get_int(s, "restart_on");
			scale_to_render = obs_data_get_bool(s, "scale_to_render");
			fps = std::max(1.0, (double)obs_data_get_int(s, "fps"));
			speed = obs_data_get_double(s, "speed") / 100;
			mtime = file_mtime(sp->path);
		}
		dirty = true;
	}

	void tick(float seconds)
	{
		std::shared_ptr<const Spec> sp;
		bool animate, finished = false;
		double t, outro;
		{
			std::lock_guard lock(mutex);
			sp = spec;
			double dur;
			{
				std::lock_guard l(info->mutex);
				animate = info->animated;
				dur = info->duration;
			}
			const svg::Timeline &tl = sp->opts.timeline;
			if (animate && playing) {
				time += seconds * speed;
				if (dur > 0 && time >= dur && !tl.active()) {
					if (loop) {
						time = std::fmod(time, dur);
					} else {
						time = dur;
						playing = false;
						ended = finished = true;
					}
				}
			}
			if (tl.active() && playing) {
				if (outro_at == svg::never && tl.hold > 0 && time >= tl.intro_end() + tl.hold)
					outro_at = tl.intro_end() + tl.hold;
				if (time >= outro_at + (tl.outro.on() ? tl.outro.duration : 0)) {
					playing = false; // final (outro) frame stays up; nothing left to rasterize
					ended = finished = true; // Play in the media controls replays from the intro
					dirty = true;
					if (tl.hide_after)
						hide_scene_items();
				}
			}
			t = time;
			outro = outro_at;
			if ((check_timer += seconds) >= 1.f) {
				check_timer = 0;
				check_file_changed(source, sp->path, mtime);
			}
		}
		if (finished) // signal outside the lock: handlers may query the source
			obs_source_media_ended(source);
		// Rasterize at the largest scale this source was drawn at last frame.
		bool rendered = frame_scale > 0;
		float scale = scale_to_render && rendered ? std::clamp(frame_scale, 0.1f, 8.f) : 1.f;
		frame_scale = 0;
		if (!rendered && requested_scale > 0)
			scale = requested_scale;
		if (requested_scale <= 0 || std::abs(scale - requested_scale) / requested_scale > 0.05f)
			dirty = true;
		else
			scale = requested_scale;
		since += seconds;
		if (dirty.exchange(false) || (animate && rendered && playing && since >= 1.0 / fps))
			request(sp, t, outro, scale);
	}

	void request(std::shared_ptr<const Spec> sp, double t, double outro, float scale)
	{
		requested_scale = scale;
		since = 0;
		uint64_t ver;
		{
			std::lock_guard lock(mutex);
			ver = version;
		}
		serial->post([sp, t, outro, scale, ver, w = worker, info = info, tex = tex, weak = weak] {
			if (!w->model || w->version != ver) {
				w->outro = svg::never;
				bool ok = true;
				std::string text = sp->path.empty() ? sp->text : read_file(sp->path, &ok), error;
				w->model = ok && !trim(text).empty() ? svg::Model::load(text, sp->opts, error)
								     : nullptr;
				w->version = ver;
				if (!ok)
					error = "Could not read " + sp->path;
				if (!error.empty())
					obs_log(LOG_WARNING, "%s", error.c_str());
				bool colors_changed;
				{
					std::lock_guard lock(info->mutex);
					std::vector<uint32_t> colors = w->model ? w->model->colors
										: std::vector<uint32_t>();
					colors_changed = colors != info->colors;
					info->colors = colors;
					info->iw = w->model ? w->model->width : 0;
					info->ih = w->model ? w->model->height : 0;
					info->animated = w->model && w->model->animated();
					info->duration = w->model ? w->model->duration() : 0;
				}
				if (colors_changed)
					if (obs_source_t *src = obs_weak_source_get_source(weak.get())) {
						obs_source_update_properties(src);
						obs_source_release(src);
					}
			}
			if (!w->model) {
				tex->clear();
				return;
			}
			if (w->outro != outro)
				w->model->set_outro(w->outro = outro);
			float lw, lh;
			sp->logical_size(w->model->width, w->model->height, lw, lh);
			auto px = [&](float v) {
				return (uint32_t)std::clamp(std::lround(v * scale), 1l, 8192l);
			};
			auto frame = w->model->render(t, px(lw), px(lh));
			if (frame)
				svg::apply_paint(*frame, sp->post, sp->opacity);
			tex->set(frame);
		});
	}

	void size(float &w, float &h)
	{
		std::shared_ptr<const Spec> sp;
		{
			std::lock_guard lock(mutex);
			sp = spec;
		}
		std::lock_guard lock(info->mutex);
		sp->logical_size(info->iw, info->ih, w, h);
	}

	void render()
	{
		frame_scale = std::max(frame_scale, current_render_scale());
		float w, h;
		size(w, h);
		tex->draw(w, h);
	}

	obs_media_state state()
	{
		std::lock_guard lock(mutex);
		return ended       ? OBS_MEDIA_STATE_ENDED
		       : playing   ? OBS_MEDIA_STATE_PLAYING
		       : time == 0 ? OBS_MEDIA_STATE_STOPPED
				   : OBS_MEDIA_STATE_PAUSED;
	}

	// Intro: rewind the timeline and clear any pending outro.
	void restart(bool play = true)
	{
		{
			std::lock_guard lock(mutex);
			outro_at = svg::never;
		}
		set_playback(play, 0);
	}

	// Show/activate hook: restarts (plays the intro) when it matches the "Restart on" setting.
	void trigger(int when)
	{
		bool match;
		{
			std::lock_guard lock(mutex);
			match = restart_on == when;
		}
		if (match)
			restart();
	}

	// Outro: starts now (no-op if already running); hides the item afterwards if configured.
	void play_outro()
	{
		std::lock_guard lock(mutex);
		if (outro_at == svg::never)
			outro_at = time;
		playing = true;
		ended = false;
		dirty = true;
	}

	// Hides every scene item (including inside groups) that shows this source, on the UI thread.
	void hide_scene_items()
	{
		obs_queue_task(
			OBS_TASK_UI,
			[](void *p) {
				obs_weak_source_t *weak = static_cast<obs_weak_source_t *>(p);
				if (obs_source_t *src = obs_weak_source_get_source(weak)) {
					obs_enum_scenes(
						[](void *s, obs_source_t *scene) {
							obs_scene_enum_items(obs_scene_from_source(scene), hide_item,
									     s);
							return true;
						},
						src);
					obs_source_release(src);
				}
				obs_weak_source_release(weak);
			},
			obs_source_get_weak_source(source), false);
	}

	static bool hide_item(obs_scene_t *, obs_sceneitem_t *item, void *src)
	{
		if (obs_sceneitem_get_source(item) == src)
			obs_sceneitem_set_visible(item, false);
		if (obs_sceneitem_is_group(item))
			obs_sceneitem_group_enum_items(item, hide_item, src);
		return true;
	}

	void set_playback(bool play, double t = -1)
	{
		std::lock_guard lock(mutex);
		playing = play;
		ended = false;
		if (t >= 0)
			time = t;
		dirty = true;
	}

	// Open-ended timelines (presets, looping tracks) report their scheduled end, never less than the
	// current time, so the media controls never count down past zero.
	double media_duration()
	{
		std::lock_guard lock(mutex);
		{
			std::lock_guard l(info->mutex);
			if (info->duration >= 0)
				return info->duration;
		}
		const svg::Timeline &tl = spec->opts.timeline;
		const svg::Keyframes &k = spec->opts.keys;
		double end = tl.intro_end();
		if (tl.loop.on() && tl.loop_count > 0)
			end = std::max(end, end + tl.loop.delay + tl.loop.duration * tl.loop_count);
		if (k.active() && !k.loop)
			end = std::max(end, k.length);
		double out = outro_at != svg::never ? outro_at : tl.hold > 0 ? tl.intro_end() + tl.hold : svg::never;
		if (tl.outro.on() && out != svg::never)
			end = out + tl.outro.duration;
		return std::max(end, time);
	}

	obs_properties_t *properties();

	obs_source_t *source;
	Kind kind;
	std::shared_ptr<obs_weak_source_t> weak;
	std::shared_ptr<Info> info = std::make_shared<Info>();
	std::shared_ptr<Worker> worker = std::make_shared<Worker>();
	std::shared_ptr<Serial> serial = std::make_shared<Serial>();
	std::shared_ptr<Texture> tex = std::make_shared<Texture>();

	std::mutex mutex; // guards everything below until the graphics-thread section
	std::shared_ptr<const Spec> spec = std::make_shared<Spec>();
	uint64_t version = 0;
	double time = 0, fps = 30, speed = 1;
	double outro_at = svg::never;
	int restart_on = 2; // 0 never, 1 when shown in any view, 2 when active in program
	bool playing = true, ended = false, loop = true, scale_to_render = true;
	time_t mtime = 0;
	float check_timer = 0;

	// graphics thread
	std::atomic<bool> dirty = true;
	float frame_scale = 0, requested_scale = 0;
	double since = 0;

private:
	static void build_text(obs_data_t *s, Spec &sp);
	static void build_shape(obs_data_t *s, Spec &sp);
};

void SvgSource::build_text(obs_data_t *s, Spec &sp)
{
	obs_data_t *font = obs_data_get_obj(s, "font");
	std::string face = font ? obs_data_get_string(font, "face") : "Arial";
	double size = font ? std::max<long long>(1, obs_data_get_int(font, "size")) : 64;
	long long flags = font ? obs_data_get_int(font, "flags") : 0;
	obs_data_release(font);

	static const char *anchors[] = {"start", "middle", "end"};
	double lh = size * obs_data_get_double(s, "line_spacing") / 100;
	std::string defs, tspans, text = obs_data_get_string(s, "text");
	std::erase(text, '\r');
	size_t line = 0;
	for (size_t b = 0, e;; b = e + 1, line++) {
		e = text.find('\n', b);
		std::string l = text.substr(b, e == std::string::npos ? std::string::npos : e - b);
		tspans += "<tspan x=\"0\" dy=\"" + num(line ? lh : 0) + "\">" +
			  (l.empty() ? "&#160;" : svg::xml_escape(l)) + "</tspan>";
		if (e == std::string::npos)
			break;
	}
	std::string attrs = "y=\"" + num(size) + "\" font-family=\"'" + svg::xml_escape(face) + "', sans-serif\"" +
			    " font-size=\"" + num(size) + "\" font-weight=\"" +
			    (flags & OBS_FONT_BOLD ? "bold" : "normal") + "\" font-style=\"" +
			    (flags & OBS_FONT_ITALIC ? "italic" : "normal") + "\" text-anchor=\"" +
			    anchors[std::clamp<long long>(obs_data_get_int(s, "align"), 0, 2)] + "\"";
	if (flags & (OBS_FONT_UNDERLINE | OBS_FONT_STRIKEOUT))
		attrs += std::string(" text-decoration=\"") + (flags & OBS_FONT_UNDERLINE ? "underline " : "") +
			 (flags & OBS_FONT_STRIKEOUT ? "line-through" : "") + "\"";
	std::string body;
	double outline = obs_data_get_bool(s, "outline") ? obs_data_get_double(s, "outline_width") : 0;
	if (outline > 0) {
		Paint op{Paint::Solid, from_obs(obs_data_get_int(s, "outline_color"))};
		body += "<text " + attrs + " fill=\"none\" stroke=\"" + svg::paint_svg(op, "", defs) +
			"\" stroke-width=\"" + num(outline * 2) + "\" stroke-linejoin=\"round\">" + tspans + "</text>";
	}
	body += "<text " + attrs + " fill=\"" + svg::paint_svg(read_paint(s, "fill"), "vfill", defs) + "\">" + tspans +
		"</text>";
	sp.text = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"1\" height=\"1\" xml:space=\"preserve\"><defs>" +
		  defs + "</defs>" + body + "</svg>";
	sp.opts.fit_content = true;
	sp.opts.padding = float(outline + 2);
}

void SvgSource::build_shape(obs_data_t *s, Spec &sp)
{
	double w = std::max<long long>(1, obs_data_get_int(s, "shape_width"));
	double h = std::max<long long>(1, obs_data_get_int(s, "shape_height"));
	double sw = obs_data_get_bool(s, "stroke") ? obs_data_get_double(s, "stroke_width") : 0, in = sw / 2;
	std::string defs, fill = svg::paint_svg(read_paint(s, "fill"), "vfill", defs);
	std::string stroke = sw > 0 ? hex(from_obs(obs_data_get_int(s, "stroke_color")), false) : "none";
	if (sw > 0 && from_obs(obs_data_get_int(s, "stroke_color")).a < 255)
		stroke = svg::paint_svg({Paint::Solid, from_obs(obs_data_get_int(s, "stroke_color"))}, "", defs);
	std::string shape;
	auto type = obs_data_get_string(s, "shape");
	auto points = [&](int count, double inner) {
		std::string pts;
		for (int i = 0; i < count; i++) {
			double a = -std::numbers::pi / 2 + i * 2 * std::numbers::pi / count,
			       k = inner > 0 && i % 2 ? inner : 1;
			pts += num(w / 2 + (w / 2 - in) * k * std::cos(a)) + "," +
			       num(h / 2 + (h / 2 - in) * k * std::sin(a)) + " ";
		}
		return "<polygon points=\"" + pts + "\"";
	};
	int sides = (int)std::max<long long>(3, obs_data_get_int(s, "sides"));
	if (!strcmp(type, "ellipse"))
		shape = "<ellipse cx=\"" + num(w / 2) + "\" cy=\"" + num(h / 2) + "\" rx=\"" + num(w / 2 - in) +
			"\" ry=\"" + num(h / 2 - in) + "\"";
	else if (!strcmp(type, "polygon"))
		shape = points(sides, 0);
	else if (!strcmp(type, "star"))
		shape = points(sides * 2, obs_data_get_double(s, "inner_radius") / 100);
	else if (!strcmp(type, "line")) {
		if (sw <= 0) {
			stroke = fill;
			sw = h;
		}
		shape = "<line x1=\"" + num(in) + "\" y1=\"" + num(h / 2) + "\" x2=\"" + num(w - in) + "\" y2=\"" +
			num(h / 2) + "\" stroke-linecap=\"butt\"";
		fill = "none";
	} else
		shape = "<rect x=\"" + num(in) + "\" y=\"" + num(in) + "\" width=\"" + num(w - sw) + "\" height=\"" +
			num(h - sw) + "\" rx=\"" + num(obs_data_get_double(s, "radius")) + "\"";
	sp.text = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" + num(w) + "\" height=\"" + num(h) +
		  "\" viewBox=\"0 0 " + num(w) + " " + num(h) + "\"><defs>" + defs + "</defs>" + shape +
		  " id=\"shape\" fill=\"" + fill + "\" stroke=\"" + stroke + "\" stroke-width=\"" + num(sw) +
		  "\" stroke-linejoin=\"round\"/></svg>";
}

/* ------------------------------------------------------------ properties -- */

static void add_common(obs_properties_t *p, bool media)
{
	auto *css = obs_properties_add_text(p, "css", obs_module_text("CustomCSS"), OBS_TEXT_MULTILINE);
	obs_property_set_long_description(css, obs_module_text("CustomCSS.Description"));
	obs_properties_add_bool(p, "scale_to_render", obs_module_text("ScaleToRender"));

	obs_properties_t *anim = obs_properties_create();
	obs_properties_add_bool(anim, "loop", obs_module_text("Loop"));
	auto *restart = obs_properties_add_list(anim, "restart_on", obs_module_text("RestartOn"), OBS_COMBO_TYPE_LIST,
						OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(restart, obs_module_text("RestartOn.Never"), 0);
	obs_property_list_add_int(restart, obs_module_text("RestartOn.Show"), 1);
	obs_property_list_add_int(restart, obs_module_text("RestartOn.Activate"), 2);
	auto *fps = obs_properties_add_int_slider(anim, "fps", obs_module_text("FpsCap"), 1, 240, 1);
	obs_property_set_long_description(fps, obs_module_text("FpsCap.Description"));
	auto *speed = obs_properties_add_float_slider(anim, "speed", obs_module_text("Speed"), 1, 400, 1);
	obs_property_float_set_suffix(speed, "%");
	obs_properties_add_group(p, "animation", obs_module_text(media ? "Animation" : "Animation.Css"),
				 OBS_GROUP_NORMAL, anim);
}

static void common_defaults(obs_data_t *s)
{
	obs_data_set_default_bool(s, "scale_to_render", true);
	obs_data_set_default_bool(s, "loop", true);
	obs_data_set_default_int(s, "fps", 60);
	obs_data_set_default_double(s, "speed", 100);
	obs_data_set_default_int(s, "restart_on", 2);
	for (auto [pre, dur, easing] : {std::tuple{"intro", 0.6, "ease-out"}, std::tuple{"loop", 2.0, "ease-in-out"},
					std::tuple{"outro", 0.6, "ease-in"}}) {
		obs_data_set_default_string(s, key(pre, "preset").c_str(), "none");
		obs_data_set_default_double(s, key(pre, "duration").c_str(), dur);
		obs_data_set_default_string(s, key(pre, "easing").c_str(), easing);
	}
	obs_data_set_default_double(s, "loop_amount", 100);
	obs_data_set_default_double(s, "anim_margin", 10);
	obs_data_set_default_int(s, "loop_color1", 0xFFFFFFFF);
	obs_data_set_default_int(s, "loop_color2", 0xFF0000FF);
}

svg::Timeline read_timeline(obs_data_t *s)
{
	svg::Timeline tl;
	for (auto [clip, pre] :
	     {std::pair{&tl.intro, "intro"}, std::pair{&tl.loop, "loop"}, std::pair{&tl.outro, "outro"}}) {
		clip->preset = obs_data_get_string(s, key(pre, "preset").c_str());
		clip->duration = obs_data_get_double(s, key(pre, "duration").c_str());
		clip->delay = obs_data_get_double(s, key(pre, "delay").c_str());
		clip->easing = obs_data_get_string(s, key(pre, "easing").c_str());
	}
	tl.loop_target = trim(obs_data_get_string(s, "loop_target"));
	tl.loop_count = (double)obs_data_get_int(s, "loop_count");
	tl.loop_alternate = obs_data_get_bool(s, "loop_alternate");
	tl.amount = obs_data_get_double(s, "loop_amount") / 100;
	tl.color1 = from_obs(obs_data_get_int(s, "loop_color1"));
	tl.color2 = from_obs(obs_data_get_int(s, "loop_color2"));
	tl.hold = obs_data_get_double(s, "outro_hold");
	tl.hide_after = obs_data_get_bool(s, "outro_hide");
	tl.margin = obs_data_get_double(s, "anim_margin") / 100;
	return tl;
}

// Intro / Loop / Outro preset groups.
static void add_timeline(obs_properties_t *p, SvgSource *self)
{
	auto clip = [&](const char *pre, const char *title, const std::vector<svg::Preset> &presets, bool delay) {
		obs_properties_t *g = obs_properties_create();
		auto *list = obs_properties_add_list(g, key(pre, "preset").c_str(), obs_module_text("Preset"),
						     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
		for (auto &pr : presets)
			obs_property_list_add_string(list, obs_module_text(pr.label), pr.id);
		auto *d = obs_properties_add_float_slider(g, key(pre, "duration").c_str(), obs_module_text("Duration"),
							  0.05, 30, 0.05);
		obs_property_float_set_suffix(d, " s");
		if (delay)
			obs_property_float_set_suffix(obs_properties_add_float_slider(g, key(pre, "delay").c_str(),
										      obs_module_text("Delay"), 0, 30,
										      0.05),
						      " s");
		auto *e = obs_properties_add_list(g, key(pre, "easing").c_str(), obs_module_text("Easing"),
						  OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
		for (auto &pr : svg::easings())
			obs_property_list_add_string(e, obs_module_text(pr.label), pr.id);
		obs_properties_add_group(p, (std::string(pre) + "_group").c_str(), obs_module_text(title),
					 OBS_GROUP_NORMAL, g);
		return g;
	};
	obs_properties_t *intro = clip("intro", "Intro", svg::entrance_presets(), true);
	obs_properties_add_button2(
		intro, "play_intro", obs_module_text("PlayIntro"),
		[](obs_properties_t *, obs_property_t *, void *d) {
			static_cast<SvgSource *>(d)->restart();
			return false;
		},
		self);
	obs_properties_t *loop = clip("loop", "Emphasis", svg::emphasis_presets(), true);
	auto *count = obs_properties_add_int(loop, "loop_count", obs_module_text("RepeatCount"), 0, 10000, 1);
	obs_property_set_long_description(count, obs_module_text("RepeatCount.Description"));
	obs_properties_add_bool(loop, "loop_alternate", obs_module_text("Alternate"));
	auto *margin = obs_properties_add_float_slider(loop, "anim_margin", obs_module_text("Margin"), 0, 100, 1);
	obs_property_float_set_suffix(margin, "%");
	obs_property_set_long_description(margin, obs_module_text("Margin.Description"));
	auto *amount = obs_properties_add_float_slider(loop, "loop_amount", obs_module_text("Intensity"), 10, 300, 5);
	obs_property_float_set_suffix(amount, "%");
	auto *target = obs_properties_add_text(loop, "loop_target", obs_module_text("Target"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(target, obs_module_text("Target.Description"));
	obs_properties_add_color_alpha(loop, "loop_color1", obs_module_text("Paint.Color1"));
	obs_properties_add_color_alpha(loop, "loop_color2", obs_module_text("Paint.Color2"));
	obs_property_set_modified_callback(
		obs_properties_get(loop, "loop_preset"), [](obs_properties_t *props, obs_property_t *, obs_data_t *s) {
			bool color = !strcmp(obs_data_get_string(s, "loop_preset"), "color");
			obs_property_set_visible(obs_properties_get(props, "loop_color1"), color);
			obs_property_set_visible(obs_properties_get(props, "loop_color2"), color);
			obs_property_set_visible(obs_properties_get(props, "loop_amount"), !color);
			return true;
		});
	obs_properties_t *outro = clip("outro", "Outro", svg::entrance_presets(), false);
	auto *hold = obs_properties_add_float_slider(outro, "outro_hold", obs_module_text("Hold"), 0, 600, 0.5);
	obs_property_float_set_suffix(hold, " s");
	obs_property_set_long_description(hold, obs_module_text("Hold.Description"));
	obs_properties_add_bool(outro, "outro_hide", obs_module_text("HideAfterOutro"));
	obs_properties_add_button2(
		outro, "play_outro", obs_module_text("PlayOutro"),
		[](obs_properties_t *, obs_property_t *, void *d) {
			static_cast<SvgSource *>(d)->play_outro();
			return false;
		},
		self);
}

obs_properties_t *SvgSource::properties()
{
	obs_properties_t *p = obs_properties_create();
	obs_properties_add_button2(
		p, "open_editor", obs_module_text("OpenEditor"),
		[](obs_properties_t *, obs_property_t *, void *d) {
			open_editor(static_cast<SvgSource *>(d)->source);
			return false;
		},
		this);
	if (kind == Text) {
		obs_properties_add_font(p, "font", obs_module_text("Font"));
		obs_properties_add_text(p, "text", obs_module_text("Text"), OBS_TEXT_MULTILINE);
		auto *align = obs_properties_add_list(p, "align", obs_module_text("Align"), OBS_COMBO_TYPE_LIST,
						      OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(align, obs_module_text("Align.Left"), 0);
		obs_property_list_add_int(align, obs_module_text("Align.Center"), 1);
		obs_property_list_add_int(align, obs_module_text("Align.Right"), 2);
		obs_properties_add_float_slider(p, "line_spacing", obs_module_text("LineSpacing"), 50, 300, 1);
		add_paint(p, "fill", obs_module_text("Fill"), false);
		obs_properties_t *o = obs_properties_create();
		obs_properties_add_color_alpha(o, "outline_color", obs_module_text("Color"));
		obs_properties_add_float_slider(o, "outline_width", obs_module_text("Width"), 0.5, 64, 0.5);
		obs_properties_add_group(p, "outline", obs_module_text("Outline"), OBS_GROUP_CHECKABLE, o);
	} else if (kind == Shape) {
		auto *type = obs_properties_add_list(p, "shape", obs_module_text("Shape"), OBS_COMBO_TYPE_LIST,
						     OBS_COMBO_FORMAT_STRING);
		for (const char *t : {"rect", "ellipse", "polygon", "star", "line"})
			obs_property_list_add_string(type, obs_module_text((std::string("Shape.") + t).c_str()), t);
		obs_properties_add_int(p, "shape_width", obs_module_text("Width"), 1, 16384, 1);
		obs_properties_add_int(p, "shape_height", obs_module_text("Height"), 1, 16384, 1);
		obs_properties_add_float_slider(p, "radius", obs_module_text("CornerRadius"), 0, 2048, 1);
		obs_properties_add_int_slider(p, "sides", obs_module_text("Sides"), 3, 64, 1);
		obs_properties_add_float_slider(p, "inner_radius", obs_module_text("InnerRadius"), 1, 100, 1);
		obs_property_set_modified_callback(type, [](obs_properties_t *props, obs_property_t *, obs_data_t *s) {
			std::string t = obs_data_get_string(s, "shape");
			obs_property_set_visible(obs_properties_get(props, "radius"), t == "rect");
			obs_property_set_visible(obs_properties_get(props, "sides"), t == "polygon" || t == "star");
			obs_property_set_visible(obs_properties_get(props, "inner_radius"), t == "star");
			return true;
		});
		add_paint(p, "fill", obs_module_text("Fill"), false);
		obs_properties_t *o = obs_properties_create();
		obs_properties_add_color_alpha(o, "stroke_color", obs_module_text("Color"));
		obs_properties_add_float_slider(o, "stroke_width", obs_module_text("Width"), 0.5, 256, 0.5);
		obs_properties_add_group(p, "stroke", obs_module_text("Stroke"), OBS_GROUP_CHECKABLE, o);
	} else {
		obs_properties_add_path(p, "file", obs_module_text("File"), OBS_PATH_FILE,
					"SVG (*.svg);;All Files (*.*)", nullptr);
		auto *inline_svg =
			obs_properties_add_text(p, "svg_text", obs_module_text("InlineSvg"), OBS_TEXT_MULTILINE);
		obs_property_set_long_description(inline_svg, obs_module_text("InlineSvg.Description"));

		obs_properties_t *size = obs_properties_create();
		auto *w = obs_properties_add_int(size, "width", obs_module_text("Width"), 0, 16384, 1);
		auto *h = obs_properties_add_int(size, "height", obs_module_text("Height"), 0, 16384, 1);
		obs_property_set_long_description(w, obs_module_text("Size.Auto"));
		obs_property_set_long_description(h, obs_module_text("Size.Auto"));
		obs_properties_add_bool(size, "keep_aspect", obs_module_text("KeepAspect"));
		obs_properties_add_group(p, "size", obs_module_text("Size"), OBS_GROUP_NORMAL, size);

		obs_properties_t *color = obs_properties_create();
		add_paint(color, "tint", obs_module_text("Tint"), true);
		obs_properties_add_float_slider(color, "opacity", obs_module_text("Opacity"), 0, 100, 1);
		obs_properties_add_float_slider(color, "fill_opacity", obs_module_text("FillOpacity"), 0, 100, 1);
		obs_properties_add_float_slider(color, "stroke_opacity", obs_module_text("StrokeOpacity"), 0, 100, 1);
		obs_properties_add_bool(color, "use_current_color", obs_module_text("UseCurrentColor"));
		obs_properties_add_color(color, "current_color", obs_module_text("CurrentColor"));
		obs_properties_add_group(p, "coloring", obs_module_text("Coloring"), OBS_GROUP_NORMAL, color);

		std::vector<uint32_t> colors;
		{
			std::lock_guard lock(info->mutex);
			colors = info->colors;
		}
		obs_properties_t *remap = obs_properties_create();
		obs_data_t *settings = obs_source_get_settings(source);
		for (uint32_t c : colors) {
			RGBA orig{uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c)};
			std::string name = "remap_" + hex(orig).substr(1);
			obs_data_set_default_int(settings, name.c_str(), to_obs(orig));
			obs_properties_add_color_alpha(remap, name.c_str(), hex(orig).c_str());
		}
		obs_data_release(settings);
		obs_properties_add_button2(
			remap, "remap_reset", obs_module_text("ResetColors"),
			[](obs_properties_t *, obs_property_t *, void *d) {
				auto *self = static_cast<SvgSource *>(d);
				obs_data_t *s = obs_source_get_settings(self->source);
				obs_data_item_t *item = obs_data_first(s);
				for (; item; obs_data_item_next(&item))
					if (std::string(obs_data_item_get_name(item)).starts_with("remap_"))
						obs_data_item_unset_user_value(item);
				obs_data_release(s);
				obs_source_update(self->source, nullptr);
				return true;
			},
			this);
		obs_properties_add_group(p, "remap", obs_module_text("ColorRemap"), OBS_GROUP_NORMAL, remap);
	}
	add_timeline(p, this);
	add_common(p, kind == SvgFile);
	return p;
}

/* ------------------------------------------------------------ editor api -- */

static SvgSource *as_vector(obs_source_t *src)
{
	const char *id = src ? obs_source_get_unversioned_id(src) : nullptr;
	if (!id ||
	    (strcmp(id, "vector_svg_source") && strcmp(id, "vector_text_source") && strcmp(id, "vector_shape_source")))
		return nullptr;
	return static_cast<SvgSource *>(obs_obj_get_data(src));
}

bool is_vector_source(obs_source_t *src)
{
	return as_vector(src);
}

bool source_document(obs_source_t *src, std::string &text, svg::Options &opts, uint64_t &version)
{
	SvgSource *s = as_vector(src);
	if (!s)
		return false;
	std::shared_ptr<const Spec> sp;
	{
		std::lock_guard lock(s->mutex);
		sp = s->spec;
		version = s->version;
	}
	bool ok = true;
	text = sp->path.empty() ? sp->text : read_file(sp->path, &ok);
	opts = sp->opts;
	return ok;
}

void source_seek(obs_source_t *src, double t, bool play)
{
	if (SvgSource *s = as_vector(src))
		s->set_playback(play, t);
}

svg::Keyframes read_keyframes(obs_data_t *s)
{
	svg::Keyframes k;
	obs_data_t *e = obs_data_get_obj(s, "editor");
	if (!e)
		return k;
	k.length = obs_data_has_user_value(e, "length") ? obs_data_get_double(e, "length") : 5;
	k.loop = obs_data_get_bool(e, "loop");
	obs_data_array_t *tracks = obs_data_get_array(e, "tracks");
	for (size_t i = 0; i < obs_data_array_count(tracks); i++) {
		obs_data_t *t = obs_data_array_item(tracks, i);
		auto &tr = k.tracks.emplace_back();
		tr.target = obs_data_get_string(t, "target");
		tr.prop = obs_data_get_string(t, "prop");
		obs_data_array_t *keys = obs_data_get_array(t, "keys");
		for (size_t j = 0; j < obs_data_array_count(keys); j++) {
			obs_data_t *kd = obs_data_array_item(keys, j);
			tr.keys.push_back({obs_data_get_double(kd, "t"), obs_data_get_string(kd, "v"),
					   obs_data_get_string(kd, "e")});
			obs_data_release(kd);
		}
		std::stable_sort(tr.keys.begin(), tr.keys.end(), [](auto &a, auto &b) { return a.t < b.t; });
		obs_data_array_release(keys);
		obs_data_release(t);
	}
	obs_data_array_release(tracks);
	obs_data_release(e);
	return k;
}

void write_keyframes(obs_data_t *s, const svg::Keyframes &k)
{
	obs_data_t *e = obs_data_create();
	obs_data_array_t *tracks = obs_data_array_create();
	obs_data_set_double(e, "length", k.length);
	obs_data_set_bool(e, "loop", k.loop);
	for (auto &tr : k.tracks) {
		obs_data_t *t = obs_data_create();
		obs_data_array_t *keys = obs_data_array_create();
		obs_data_set_string(t, "target", tr.target.c_str());
		obs_data_set_string(t, "prop", tr.prop.c_str());
		for (auto &key : tr.keys) {
			obs_data_t *kd = obs_data_create();
			obs_data_set_double(kd, "t", key.t);
			obs_data_set_string(kd, "v", key.value.c_str());
			obs_data_set_string(kd, "e", key.easing.c_str());
			obs_data_array_push_back(keys, kd);
			obs_data_release(kd);
		}
		obs_data_set_array(t, "keys", keys);
		obs_data_array_push_back(tracks, t);
		obs_data_array_release(keys);
		obs_data_release(t);
	}
	obs_data_set_array(e, "tracks", tracks);
	obs_data_set_obj(s, "editor", e);
	obs_data_array_release(tracks);
	obs_data_release(e);
}

/* ---------------------------------------------------------- registration -- */

template<Kind K> static void register_kind(const char *id, const char *name_key, obs_icon_type icon)
{
	obs_source_info info = {};
	info.id = id;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB |
			    (K == SvgFile ? OBS_SOURCE_CONTROLLABLE_MEDIA : 0);
	info.icon_type = icon;
	info.type_data = (void *)name_key;
	info.get_name = [](void *type_data) {
		return obs_module_text(static_cast<const char *>(type_data));
	};
	info.create = [](obs_data_t *s, obs_source_t *src) -> void * {
		auto *d = new SvgSource(src, K);
		d->update(s);
		return d;
	};
	info.destroy = [](void *d) {
		delete static_cast<SvgSource *>(d);
	};
	info.update = [](void *d, obs_data_t *s) {
		static_cast<SvgSource *>(d)->update(s);
	};
	info.get_properties = [](void *d) {
		return static_cast<SvgSource *>(d)->properties();
	};
	info.get_defaults = [](obs_data_t *s) {
		common_defaults(s);
		if (K == SvgFile) {
			obs_data_set_default_bool(s, "keep_aspect", true);
			paint_defaults(s, "tint", Paint::None);
			obs_data_set_default_double(s, "opacity", 100);
			obs_data_set_default_double(s, "fill_opacity", 100);
			obs_data_set_default_double(s, "stroke_opacity", 100);
			obs_data_set_default_int(s, "current_color", 0xFFFFFFFF);
		} else if (K == Text) {
			obs_data_t *font = obs_data_create();
			obs_data_set_default_string(font, "face", "Arial");
			obs_data_set_default_int(font, "size", 72);
			obs_data_set_default_obj(s, "font", font);
			obs_data_release(font);
			obs_data_set_default_string(s, "text", "Vector");
			obs_data_set_default_double(s, "line_spacing", 120);
			paint_defaults(s, "fill", Paint::Solid);
			obs_data_set_default_int(s, "outline_color", 0xFF000000);
			obs_data_set_default_double(s, "outline_width", 4);
		} else {
			obs_data_set_default_string(s, "shape", "rect");
			obs_data_set_default_int(s, "shape_width", 400);
			obs_data_set_default_int(s, "shape_height", 200);
			obs_data_set_default_double(s, "radius", 24);
			obs_data_set_default_int(s, "sides", 5);
			obs_data_set_default_double(s, "inner_radius", 50);
			paint_defaults(s, "fill", Paint::Solid);
			obs_data_set_default_int(s, "stroke_color", 0xFF000000);
			obs_data_set_default_double(s, "stroke_width", 4);
		}
	};
	info.video_tick = [](void *d, float s) {
		static_cast<SvgSource *>(d)->tick(s);
	};
	info.video_render = [](void *d, gs_effect_t *) {
		static_cast<SvgSource *>(d)->render();
	};
	info.get_width = [](void *d) {
		float w, h;
		static_cast<SvgSource *>(d)->size(w, h);
		return (uint32_t)std::lround(w);
	};
	info.get_height = [](void *d) {
		float w, h;
		static_cast<SvgSource *>(d)->size(w, h);
		return (uint32_t)std::lround(h);
	};
	info.activate = [](void *v) {
		static_cast<SvgSource *>(v)->trigger(2);
	};
	info.show = [](void *v) {
		static_cast<SvgSource *>(v)->trigger(1);
	};
	if (K == SvgFile) {
		info.media_play_pause = [](void *v, bool pause) {
			auto *d = static_cast<SvgSource *>(v);
			if (!pause && d->state() == OBS_MEDIA_STATE_ENDED)
				d->restart();
			else
				d->set_playback(!pause);
		};
		info.media_restart = [](void *d) {
			static_cast<SvgSource *>(d)->restart();
		};
		info.media_stop = [](void *d) {
			static_cast<SvgSource *>(d)->restart(false);
		};
		info.media_get_state = [](void *d) {
			return static_cast<SvgSource *>(d)->state();
		};
		info.media_get_time = [](void *v) {
			auto *d = static_cast<SvgSource *>(v);
			std::lock_guard lock(d->mutex);
			return int64_t(d->time * 1000);
		};
		info.media_set_time = [](void *v, int64_t ms) {
			auto *d = static_cast<SvgSource *>(v);
			bool playing;
			{
				std::lock_guard lock(d->mutex);
				playing = d->playing;
			}
			d->set_playback(playing, ms / 1000.0);
		};
		info.media_get_duration = [](void *v) {
			return int64_t(static_cast<SvgSource *>(v)->media_duration() * 1000);
		};
	}
	obs_register_source(&info);
}

void register_svg_sources()
{
	register_kind<SvgFile>("vector_svg_source", "SvgSource", OBS_ICON_TYPE_IMAGE);
	register_kind<Text>("vector_text_source", "TextSource", OBS_ICON_TYPE_TEXT);
	register_kind<Shape>("vector_shape_source", "ShapeSource", OBS_ICON_TYPE_COLOR);
}

} // namespace vector

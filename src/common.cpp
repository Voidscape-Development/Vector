#include "common.hpp"

#include <graphics/matrix4.h>
#include <util/platform.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace vector {

namespace pool {
static std::mutex mutex;
static std::condition_variable cv;
static std::deque<std::function<void()>> jobs;
static std::vector<std::thread> threads;
static bool stopping = false;

void start()
{
	stopping = false;
	unsigned n = std::clamp(std::thread::hardware_concurrency() / 2, 2u, 8u);
	for (unsigned i = 0; i < n; i++)
		threads.emplace_back([] {
			for (;;) {
				std::function<void()> job;
				{
					std::unique_lock lock(mutex);
					cv.wait(lock, [] { return stopping || !jobs.empty(); });
					if (jobs.empty())
						return;
					job = std::move(jobs.front());
					jobs.pop_front();
				}
				job();
			}
		});
}

void stop()
{
	{
		std::lock_guard lock(mutex);
		stopping = true;
		jobs.clear();
	}
	cv.notify_all();
	for (auto &t : threads)
		t.join();
	threads.clear();
}

void submit(std::function<void()> job)
{
	{
		std::lock_guard lock(mutex);
		if (stopping)
			return;
		jobs.push_back(std::move(job));
	}
	cv.notify_one();
}
} // namespace pool

void Serial::post(std::function<void()> job)
{
	std::lock_guard lock(mutex);
	next = std::move(job);
	if (!running) {
		running = true;
		pool::submit([self = shared_from_this()] { self->run(); });
	}
}

bool Serial::busy()
{
	std::lock_guard lock(mutex);
	return running;
}

void Serial::run()
{
	for (;;) {
		std::function<void()> job;
		{
			std::lock_guard lock(mutex);
			if (!next) {
				running = false;
				return;
			}
			job = std::move(next);
			next = nullptr;
		}
		job();
	}
}

// Blends two premultiplied textures; the outgoing one is stretched to the incoming one's size.
static gs_effect_t *fade_effect = nullptr;
static const char *fade_effect_src = R"(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform texture2d prev;
uniform float t;
sampler_state samp { Filter = Linear; AddressU = Clamp; AddressV = Clamp; };
struct VertData { float4 pos : POSITION; float2 uv : TEXCOORD0; };
VertData VS(VertData v)
{
	VertData o;
	o.pos = mul(float4(v.pos.xyz, 1.0), ViewProj);
	o.uv = v.uv;
	return o;
}
float4 PS(VertData v) : TARGET
{
	return lerp(prev.Sample(samp, v.uv), image.Sample(samp, v.uv), t);
}
technique Draw { pass { vertex_shader = VS(v); pixel_shader = PS(v); } }
)";

void Texture::free_effect()
{
	obs_enter_graphics();
	gs_effect_destroy(fade_effect);
	fade_effect = nullptr;
	obs_leave_graphics();
}

Texture::~Texture()
{
	if (tex || prev) {
		obs_enter_graphics();
		gs_texture_destroy(tex);
		gs_texture_destroy(prev);
		obs_leave_graphics();
	}
}

void Texture::set(FramePtr frame, float fade_seconds)
{
	std::lock_guard lock(mutex);
	fw = frame ? frame->width : 0;
	fh = frame ? frame->height : 0;
	pending = std::move(frame);
	drop = false;
	if (fade_seconds > 0)
		fade = fade_seconds;
}

void Texture::clear()
{
	std::lock_guard lock(mutex);
	pending.reset();
	drop = true;
	fade = 0;
	fw = fh = 0;
}

bool Texture::empty()
{
	std::lock_guard lock(mutex);
	return !tex && !pending;
}

void Texture::draw(float cx, float cy)
{
	FramePtr frame;
	float fade_len = 0;
	{
		std::lock_guard lock(mutex);
		frame = std::move(pending);
		if (drop) {
			gs_texture_destroy(tex);
			gs_texture_destroy(prev);
			tex = prev = nullptr;
		}
		drop = false;
		if (frame)
			fade_len = std::exchange(fade, 0.f);
	}
	if (frame && frame->width && frame->height) {
		if (fade_len > 0 && tex) { // keep the outgoing image and start blending from it
			gs_texture_destroy(prev);
			prev = std::exchange(tex, nullptr);
			fade_start = os_gettime_ns();
			fade_ns = uint64_t(fade_len * 1e9);
		}
		if (!tex || w != frame->width || h != frame->height) {
			gs_texture_destroy(tex);
			const uint8_t *data = frame->pixels.data();
			tex = gs_texture_create(frame->width, frame->height, GS_BGRA, 1, &data, GS_DYNAMIC);
			w = frame->width;
			h = frame->height;
		} else {
			gs_texture_set_image(tex, frame->pixels.data(), w * 4, false);
		}
	}
	if (!tex || cx <= 0 || cy <= 0)
		return;

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	if (prev) {
		float t = float(os_gettime_ns() - fade_start) / float(fade_ns);
		if (!fade_effect)
			fade_effect = gs_effect_create(fade_effect_src, "vector_crossfade", nullptr);
		if (t >= 1 || !fade_effect) {
			gs_texture_destroy(prev);
			prev = nullptr;
		} else {
			effect = fade_effect;
			gs_effect_set_texture(gs_effect_get_param_by_name(effect, "prev"), prev);
			gs_effect_set_float(gs_effect_get_param_by_name(effect, "t"), t * t * (3 - 2 * t));
		}
	}
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), tex);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite(tex, 0, (uint32_t)std::lround(cx), (uint32_t)std::lround(cy));
	gs_blend_state_pop();
}

float current_render_scale()
{
	struct matrix4 m;
	gs_matrix_get(&m);
	float sx = std::hypot(m.x.x, m.x.y), sy = std::hypot(m.y.x, m.y.y);
	return std::max(sx, sy);
}

void premultiply(uint8_t *p, size_t count)
{
	for (size_t i = 0; i < count; i++, p += 4) {
		uint32_t a = p[3];
		if (a == 255)
			continue;
		p[0] = uint8_t((p[0] * a + 127) / 255);
		p[1] = uint8_t((p[1] * a + 127) / 255);
		p[2] = uint8_t((p[2] * a + 127) / 255);
	}
}

RGBA from_obs(long long c)
{
	return {uint8_t(c & 0xff), uint8_t((c >> 8) & 0xff), uint8_t((c >> 16) & 0xff), uint8_t((c >> 24) & 0xff)};
}

long long to_obs(RGBA c)
{
	return (long long)((uint32_t(c.a) << 24) | (uint32_t(c.b) << 16) | (uint32_t(c.g) << 8) | c.r);
}

std::string hex(RGBA c, bool with_alpha)
{
	char buf[16];
	if (with_alpha && c.a != 255)
		snprintf(buf, sizeof buf, "#%02x%02x%02x%02x", c.r, c.g, c.b, c.a);
	else
		snprintf(buf, sizeof buf, "#%02x%02x%02x", c.r, c.g, c.b);
	return buf;
}

time_t file_mtime(const std::string &path)
{
	struct stat stats;
	return os_stat(path.c_str(), &stats) == 0 ? stats.st_mtime : 0;
}

void check_file_changed(obs_source_t *source, const std::string &path, time_t mtime)
{
	if (path.empty())
		return;
	std::shared_ptr<obs_weak_source_t> weak(obs_source_get_weak_source(source), obs_weak_source_release);
	pool::submit([weak, path, mtime] {
		if (file_mtime(path) == mtime)
			return;
		if (obs_source_t *src = obs_weak_source_get_source(weak.get())) {
			obs_source_update(src, nullptr);
			obs_source_release(src);
		}
	});
}

std::string read_file(const std::string &path, bool *ok, size_t max_bytes)
{
	std::string out;
	FILE *f = os_fopen(path.c_str(), "rb");
	if (ok)
		*ok = f != nullptr;
	if (!f)
		return out;
	char buf[65536];
	for (size_t n;
	     out.size() < max_bytes && (n = fread(buf, 1, std::min(sizeof buf, max_bytes - out.size()), f)) > 0;)
		out.append(buf, n);
	fclose(f);
	return out;
}

std::string trim(std::string_view s)
{
	size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
	return b == std::string_view::npos ? std::string() : std::string(s.substr(b, e - b + 1));
}

} // namespace vector

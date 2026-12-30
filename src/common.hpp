#pragma once

#include <obs-module.h>
#include <plugin-support.h>

#include <sys/stat.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vector {

// Shared worker pool used by every Vector source (decode, rasterize, file checks).
namespace pool {
void start();
void stop();
void submit(std::function<void()> job);
} // namespace pool

// Runs jobs on the pool one at a time; a job posted while one is queued replaces it (latest wins).
class Serial : public std::enable_shared_from_this<Serial> {
public:
	void post(std::function<void()> job);
	bool busy();

private:
	void run();
	std::mutex mutex;
	std::function<void()> next;
	bool running = false;
};

// CPU-side image: tightly packed, premultiplied BGRA.
struct Frame {
	uint32_t width = 0, height = 0;
	std::vector<uint8_t> pixels;
};
using FramePtr = std::shared_ptr<const Frame>;

// Graphics-thread texture that accepts frames from workers and draws them with premultiplied alpha.
class Texture {
public:
	~Texture();
	// any thread; fade > 0 crossfades from the current image over that many seconds
	void set(FramePtr frame, float fade = 0);
	void clear();                  // any thread
	void draw(float cx, float cy); // graphics thread
	static void free_effect();     // module unload
	bool empty();
	uint32_t width() const { return fw; }
	uint32_t height() const { return fh; }

private:
	std::atomic<uint32_t> fw = 0, fh = 0; // size of the newest frame
	std::mutex mutex;
	FramePtr pending;
	bool drop = false;
	float fade = 0;                               // crossfade length for the pending frame
	gs_texture_t *tex = nullptr, *prev = nullptr; // prev: image being faded out
	uint64_t fade_start = 0, fade_ns = 0;
	uint32_t w = 0, h = 0;
};

// Returns the uniform scale of the current graphics matrix (scene item scale), for crisp re-rasterization.
float current_render_scale();

void premultiply(uint8_t *bgra, size_t count);

// Colors: OBS stores 0xAABBGGRR; internally we use RGBA structs.
struct RGBA {
	uint8_t r = 0, g = 0, b = 0, a = 255;
	bool operator==(const RGBA &) const = default;
	uint32_t rgb() const { return (uint32_t(r) << 16) | (uint32_t(g) << 8) | b; }
};
bool parse_color(std::string_view s, RGBA &out);
std::string hex(RGBA c, bool with_alpha = false);
RGBA from_obs(long long abgr);
long long to_obs(RGBA c);

// Modification time of a file (0 if missing), and an async check that calls obs_source_update() when it changed.
time_t file_mtime(const std::string &path);
void check_file_changed(obs_source_t *source, const std::string &path, time_t mtime);

// Reads a whole file (or its first max_bytes); UTF-8 paths on every platform.
std::string read_file(const std::string &path, bool *ok = nullptr, size_t max_bytes = SIZE_MAX);
std::string trim(std::string_view s);

} // namespace vector

// Async image source: decoding (stills and animated GIF/APNG/WebP) happens on the shared worker pool;
// the graphics thread only uploads finished frames. FFmpeg decodes everything except WebP, which uses
// libwebp's animation decoder (FFmpeg < 8 cannot decode animated WebP).
#include "common.hpp"

#include <util/platform.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}
#include <webp/demux.h>

#include <atomic>
#include <map>
#include <utility>

namespace vector {

namespace {

struct Decoded {
	FramePtr frame;
	int64_t duration_ns;
};

class Decoder {
public:
	~Decoder()
	{
		WebPAnimDecoderDelete(webp);
		sws_freeContext(sws);
		av_frame_free(&frm);
		av_packet_free(&pkt);
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
	}

	bool open(const std::string &path)
	{
		std::string magic = read_file(path, nullptr, 12);
		if (magic.size() == 12 && magic.starts_with("RIFF") && magic.substr(8) == "WEBP") {
			webp_data = read_file(path);
			WebPData data{(const uint8_t *)webp_data.data(), webp_data.size()};
			WebPAnimDecoderOptions opts;
			WebPAnimDecoderOptionsInit(&opts);
			opts.color_mode = MODE_bgrA; // premultiplied BGRA, exactly what Texture expects
			webp = WebPAnimDecoderNew(&data, &opts);
			return webp && WebPAnimDecoderGetInfo(webp, &webp_info);
		}
		if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0 ||
		    avformat_find_stream_info(fmt, nullptr) < 0)
			return false;
		const AVCodec *codec = nullptr;
		stream = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
		if (stream < 0 || !(ctx = avcodec_alloc_context3(codec)))
			return false;
		avcodec_parameters_to_context(ctx, fmt->streams[stream]->codecpar);
		ctx->thread_count = 1; // parallelism comes from the pool, one decoder per job
		pkt = av_packet_alloc();
		frm = av_frame_alloc();
		return avcodec_open2(ctx, codec, nullptr) >= 0 && pkt && frm;
	}

	bool rewind()
	{
		if (webp) {
			WebPAnimDecoderReset(webp);
			webp_ts = 0;
			return true;
		}
		avcodec_flush_buffers(ctx);
		eof = false;
		return av_seek_frame(fmt, stream, 0, AVSEEK_FLAG_BACKWARD) >= 0 ||
		       avformat_seek_file(fmt, stream, 0, 0, 0, 0) >= 0;
	}

	// Next decoded frame, or false at end of stream.
	bool next(Decoded &out)
	{
		if (webp) {
			uint8_t *buf;
			int ts;
			if (!WebPAnimDecoderHasMoreFrames(webp) || !WebPAnimDecoderGetNext(webp, &buf, &ts))
				return false;
			auto f = std::make_shared<Frame>();
			f->width = webp_info.canvas_width;
			f->height = webp_info.canvas_height;
			f->pixels.assign(buf, buf + size_t(f->width) * f->height * 4);
			int64_t d = int64_t(ts - webp_ts) * 1000000;
			webp_ts = ts;
			out = {f, d < 20000000 ? 100000000 : d};
			return true;
		}
		for (;;) {
			int r = avcodec_receive_frame(ctx, frm);
			if (r == 0)
				return convert(out);
			if (r != AVERROR(EAGAIN) || eof)
				return false;
			if (av_read_frame(fmt, pkt) < 0) {
				eof = true;
				avcodec_send_packet(ctx, nullptr);
				continue;
			}
			if (pkt->stream_index == stream)
				avcodec_send_packet(ctx, pkt);
			av_packet_unref(pkt);
		}
	}

private:
	bool convert(Decoded &out)
	{
		auto f = std::make_shared<Frame>();
		f->width = frm->width;
		f->height = frm->height;
		f->pixels.resize(size_t(f->width) * f->height * 4);
		sws = sws_getCachedContext(sws, frm->width, frm->height, (AVPixelFormat)frm->format, frm->width,
					   frm->height, AV_PIX_FMT_BGRA, SWS_BICUBIC, nullptr, nullptr, nullptr);
		uint8_t *dst[4] = {f->pixels.data()};
		int stride[4] = {int(f->width * 4)};
		if (!sws || sws_scale(sws, frm->data, frm->linesize, 0, frm->height, dst, stride) <= 0) {
			av_frame_unref(frm);
			return false;
		}
		premultiply(f->pixels.data(), size_t(f->width) * f->height);
		AVRational tb = fmt->streams[stream]->time_base;
		int64_t d = av_rescale_q(frm->duration, tb, {1, 1000000000});
		out = {f, d < 20000000 ? 100000000 : d}; // browsers treat <20ms delays as 100ms
		av_frame_unref(frm);
		return true;
	}

	AVFormatContext *fmt = nullptr;
	AVCodecContext *ctx = nullptr;
	SwsContext *sws = nullptr;
	AVPacket *pkt = nullptr;
	AVFrame *frm = nullptr;
	int stream = -1;
	bool eof = false;
	WebPAnimDecoder *webp = nullptr;
	WebPAnimInfo webp_info = {};
	std::string webp_data;
	int webp_ts = 0;
};

// Fully decoded images shared between sources showing the same file.
struct Cached {
	std::vector<Decoded> frames;
};
static std::mutex cache_mutex;
static std::map<std::string, std::weak_ptr<const Cached>> cache;

struct State {
	std::mutex mutex;
	uint64_t gen = 0;
	std::shared_ptr<const Cached> image; // all frames in memory
	std::deque<Decoded> queue;           // streaming mode: decoded-ahead frames
	std::shared_ptr<Decoder> stream;     // streaming mode decoder
	bool streaming = false;
	std::string error;
};

struct ImageSource {
	obs_source_t *source;
	std::shared_ptr<State> st = std::make_shared<State>();
	std::shared_ptr<Serial> serial = std::make_shared<Serial>();
	std::shared_ptr<Texture> tex = std::make_shared<Texture>();

	std::string path;
	bool loop = true, unload_hidden = false, restart_on_activate = false;
	float transition = 0; // seconds to crossfade when the file changes on disk
	size_t budget = 256ull << 20;

	// graphics-thread playback state
	size_t index = 0;
	int64_t elapsed = 0, current_ns = 0;
	bool shown = false, loaded = false, stopped = false;
	float check_timer = 0;
	time_t mtime = 0;

	explicit ImageSource(obs_source_t *s) : source(s) {}

	void load(float fade = 0)
	{
		uint64_t gen;
		{
			std::lock_guard lock(st->mutex);
			gen = ++st->gen;
			st->image.reset();
			st->queue.clear();
			st->streaming = false;
		}
		index = 0;
		elapsed = current_ns = 0;
		stopped = false;
		loaded = true;
		if (path.empty()) {
			tex->clear();
			return;
		}
		serial->post([st = st, tex = tex, path = path, gen, budget = budget, fade]() mutable {
			struct stat stats = {};
			os_stat(path.c_str(), &stats);
			std::string key =
				path + "|" + std::to_string(stats.st_size) + "|" + std::to_string(stats.st_mtime);
			std::shared_ptr<const Cached> hit;
			{
				std::lock_guard lock(cache_mutex);
				if (auto it = cache.find(key); it != cache.end())
					hit = it->second.lock();
			}
			auto dec = std::make_unique<Decoder>();
			auto img = std::make_shared<Cached>();
			bool fits = true;
			if (!hit) {
				if (!dec->open(path)) {
					std::lock_guard lock(st->mutex);
					st->error = "Could not open " + path;
					obs_log(LOG_WARNING, "failed to open image '%s'", path.c_str());
					return;
				}
				size_t bytes = 0;
				for (Decoded d; dec->next(d);) {
					bytes += d.frame->pixels.size();
					img->frames.push_back(std::move(d));
					if (bytes > budget && img->frames.size() > 1) {
						fits = false;
						break;
					}
					if (img->frames.size() == 1) { // show the first frame as soon as it exists
						std::lock_guard lock(st->mutex);
						if (gen == st->gen)
							tex->set(img->frames[0].frame, std::exchange(fade, 0.f));
					}
				}
				if (fits) {
					hit = img;
					std::lock_guard lock(cache_mutex);
					std::erase_if(cache, [](auto &kv) { return kv.second.expired(); });
					cache[key] = hit;
				}
			}
			std::lock_guard lock(st->mutex);
			if (gen != st->gen)
				return;
			st->error.clear();
			if (hit) {
				st->image = hit;
				if (!hit->frames.empty())
					tex->set(hit->frames[0].frame, fade);
			} else {
				st->streaming = true;
				st->queue.assign(std::make_move_iterator(img->frames.begin()),
						 std::make_move_iterator(img->frames.end()));
				st->stream = std::move(dec);
			}
		});
	}

	// Streaming mode: keep a few frames decoded ahead.
	void refill(uint64_t gen)
	{
		serial->post([st = st, gen, loop = loop] {
			std::unique_lock lock(st->mutex);
			if (gen != st->gen || !st->stream)
				return;
			while (st->queue.size() < 8) {
				std::shared_ptr<Decoder> dec = st->stream;
				lock.unlock();
				Decoded d;
				bool ok = dec->next(d) || (loop && dec->rewind() && dec->next(d));
				lock.lock();
				if (gen != st->gen || !ok)
					return;
				st->queue.push_back(std::move(d));
			}
		});
	}

	void update(obs_data_t *s)
	{
		std::string file = obs_data_get_string(s, "file");
		time_t mt = file_mtime(file);
		// Same file, new contents: this update came from the on-disk change check.
		float fade = file == path && mt != mtime ? transition : 0;
		path = std::move(file);
		mtime = mt;
		transition = float(obs_data_get_int(s, "transition_ms")) / 1000.f;
		loop = obs_data_get_bool(s, "loop");
		unload_hidden = obs_data_get_bool(s, "unload");
		restart_on_activate = obs_data_get_bool(s, "restart_on_activate");
		budget = size_t(obs_data_get_int(s, "cache_mb")) << 20;
		if (!unload_hidden || shown)
			load(fade);
		else
			loaded = false;
	}

	void tick(float seconds)
	{
		// Reload when the file changes on disk (stat happens on a worker).
		if ((check_timer += seconds) >= 1.f) {
			check_timer = 0;
			check_file_changed(source, path, mtime);
		}
		if (stopped)
			return;
		int64_t ns = int64_t(seconds * 1e9);
		std::unique_lock lock(st->mutex);
		if (st->image && st->image->frames.size() > 1) {
			auto &frames = st->image->frames;
			elapsed += ns;
			bool changed = false;
			while (elapsed >= frames[index].duration_ns) {
				if (index + 1 == frames.size() && !loop) {
					stopped = true;
					break;
				}
				elapsed -= frames[index].duration_ns;
				index = (index + 1) % frames.size();
				changed = true;
			}
			if (changed)
				tex->set(frames[index].frame);
		} else if (st->streaming) {
			elapsed += ns;
			while (!st->queue.empty() && elapsed >= current_ns) {
				elapsed -= current_ns;
				current_ns = st->queue.front().duration_ns;
				tex->set(st->queue.front().frame);
				st->queue.pop_front();
			}
			if (elapsed > current_ns)
				elapsed = current_ns; // decoder fell behind: don't fast-forward
			if (st->queue.size() < 4) {
				uint64_t gen = st->gen;
				lock.unlock();
				refill(gen);
			}
		}
	}

	void set_visible(bool visible)
	{
		shown = visible;
		if (!unload_hidden)
			return;
		if (visible && !loaded)
			load();
		if (!visible) {
			std::lock_guard lock(st->mutex);
			st->gen++;
			st->image.reset();
			st->queue.clear();
			st->stream.reset();
			tex->clear();
			loaded = false;
		}
	}
};

} // namespace

static const char *image_filter =
	"All Images (*.png *.apng *.jpg *.jpeg *.bmp *.tga *.gif *.webp *.psd *.jxl *.avif *.tif *.tiff);;"
	"All Files (*.*)";

void register_image_source()
{
	obs_source_info info = {};
	info.id = "vector_async_image_source";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
	info.icon_type = OBS_ICON_TYPE_IMAGE;
	info.get_name = [](void *) {
		return obs_module_text("AsyncImage");
	};
	info.create = [](obs_data_t *s, obs_source_t *src) -> void * {
		auto *d = new ImageSource(src);
		d->update(s);
		return d;
	};
	info.destroy = [](void *d) {
		delete static_cast<ImageSource *>(d);
	};
	info.update = [](void *d, obs_data_t *s) {
		static_cast<ImageSource *>(d)->update(s);
	};
	info.get_defaults = [](obs_data_t *s) {
		obs_data_set_default_bool(s, "loop", true);
		obs_data_set_default_int(s, "cache_mb", 256);
	};
	info.get_properties = [](void *) {
		obs_properties_t *p = obs_properties_create();
		obs_properties_add_path(p, "file", obs_module_text("File"), OBS_PATH_FILE, image_filter, nullptr);
		obs_properties_add_bool(p, "loop", obs_module_text("Loop"));
		obs_properties_add_bool(p, "unload", obs_module_text("UnloadWhenHidden"));
		obs_properties_add_bool(p, "restart_on_activate", obs_module_text("RestartOnActivate"));
		auto *tr = obs_properties_add_int(p, "transition_ms", obs_module_text("Transition"), 0, 10000, 50);
		obs_property_int_set_suffix(tr, " ms");
		obs_property_set_long_description(tr, obs_module_text("Transition.Description"));
		auto *mb = obs_properties_add_int(p, "cache_mb", obs_module_text("CacheLimit"), 16, 4096, 16);
		obs_property_int_set_suffix(mb, " MB");
		obs_property_set_long_description(mb, obs_module_text("CacheLimit.Description"));
		return p;
	};
	info.show = [](void *d) {
		static_cast<ImageSource *>(d)->set_visible(true);
	};
	info.hide = [](void *d) {
		static_cast<ImageSource *>(d)->set_visible(false);
	};
	info.activate = [](void *v) {
		auto *d = static_cast<ImageSource *>(v);
		if (d->restart_on_activate)
			d->load();
	};
	info.video_tick = [](void *d, float s) {
		static_cast<ImageSource *>(d)->tick(s);
	};
	info.video_render = [](void *v, gs_effect_t *) {
		auto *d = static_cast<ImageSource *>(v);
		d->tex->draw(float(d->tex->width()), float(d->tex->height()));
	};
	info.get_width = [](void *d) {
		return static_cast<ImageSource *>(d)->tex->width();
	};
	info.get_height = [](void *d) {
		return static_cast<ImageSource *>(d)->tex->height();
	};
	obs_register_source(&info);
}

} // namespace vector

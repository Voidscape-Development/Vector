#pragma once
// Bridge between the Vector SVG sources and the animation editor dock.
#include "svg/model.hpp"

namespace vector {

// SVG/Text/Shape source state (UI thread).
bool is_vector_source(obs_source_t *src);
// The document and options as the source currently renders them; version changes on every update.
bool source_document(obs_source_t *src, std::string &text, svg::Options &opts, uint64_t &version);
void source_seek(obs_source_t *src, double t, bool play);

svg::Timeline read_timeline(obs_data_t *s);
svg::Keyframes read_keyframes(obs_data_t *s);
void write_keyframes(obs_data_t *s, const svg::Keyframes &k);

// Animation editor dock (no-op when the OBS frontend is not available).
void editor_load();
void editor_unload();
void open_editor(obs_source_t *src);

} // namespace vector

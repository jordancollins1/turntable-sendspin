#pragma once

#include <cstddef>
#include <cstdint>

static constexpr uint16_t MP3_STREAM_PORT = 8080;

void mp3_stream_init();
void mp3_stream_write_audio(const uint8_t* pcm_bytes, size_t len);
void mp3_stream_mark_signal_onset(uint32_t lookback_ms);
void mp3_stream_clear_signal_onset();

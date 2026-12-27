#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

void usb_audio_init();

// Copies the most recent ~seconds of 16 kHz / 16-bit / mono audio into a complete WAV buffer
// (ideal ~256 KB payload for fast HTTP POST to the Unraid Shazam service).
// Returns false if not enough audio has been captured yet.
bool usb_audio_snapshot_shazam_wav(std::vector<uint8_t>& out_wav, uint32_t seconds = 8);

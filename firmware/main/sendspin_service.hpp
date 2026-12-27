#pragma once

#include <cstddef>
#include <cstdint>

void sendspin_service_init();

// Thread-safe audio write called from the USB UAC capture task.
void sendspin_service_write_audio(const uint8_t* pcm_bytes, size_t len, int64_t capture_time_us);

// Opens/confirms the 5-minute pairing window (callable from Web UI or BOOT button).
void sendspin_service_confirm_pairing_window();
void sendspin_service_cancel_pairing_window();

// Wipes stored Sendspin pairing records (keeps or resets identity cleanly on reboot).
void sendspin_service_clear_pairings();

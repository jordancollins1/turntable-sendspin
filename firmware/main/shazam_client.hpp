#pragma once

#include <string>

void shazam_client_init();

// Triggers an immediate recognition attempt from the PSRAM audio ring buffer.
void shazam_client_trigger_now();

// Manual track override from the ESP32 Web UI.
void shazam_client_set_manual(const std::string& title, const std::string& artist, const std::string& album);

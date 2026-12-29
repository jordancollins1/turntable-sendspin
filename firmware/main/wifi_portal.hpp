#pragma once

#include <string>

void wifi_portal_init();
void wifi_portal_start_ap();
void wifi_portal_update_mdns(const std::string& host, const std::string& friendly_name);
bool wifi_portal_is_connected();
bool wifi_portal_is_ap_mode();

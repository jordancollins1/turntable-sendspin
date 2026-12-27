#pragma once

#include <cstdint>
#include <string>

void wifi_portal_init();
void wifi_portal_start_ap();
void wifi_portal_update_mdns(const std::string& host, const std::string& friendly_name, uint16_t sendspin_port);
bool wifi_portal_is_connected();
bool wifi_portal_is_ap_mode();

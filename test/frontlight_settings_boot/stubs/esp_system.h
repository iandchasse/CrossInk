#pragma once

constexpr int ESP_OK = 0;
inline int esp_register_shutdown_handler(void (*)()) { return ESP_OK; }

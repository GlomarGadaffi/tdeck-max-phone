#pragma once
// Captures log lines so the test can assert that no secret reaches them.
void fake_log(const char *fmt, ...);
#define ESP_LOGE(tag, ...) ((void)(tag), fake_log(__VA_ARGS__))
#define ESP_LOGW(tag, ...) ((void)(tag), fake_log(__VA_ARGS__))
#define ESP_LOGI(tag, ...) ((void)(tag), fake_log(__VA_ARGS__))
#define ESP_LOGD(tag, ...) ((void)(tag), fake_log(__VA_ARGS__))

#pragma once
#define ESP_LOGI(...) ((void)0)
#if MVT_WSS_NETWORK_OBSERVER
void logObserver(const char *, const char *, ...);
#define ESP_LOGE(...) logObserver(__VA_ARGS__)
#endif

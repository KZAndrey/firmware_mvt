#if HAS_MVT_WSS_GATEWAY
#include "MvtTlsRead.h"
#include "MvtTlsReadRetry.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cerrno>
// The firmware has one gateway client. Match its SSL parent only: never retry
// at the WS layer (partial headers), or alter unrelated HTTP/BLE/TLS callers.
static esp_transport_handle_t tlsParent;
extern "C" bool mvt_tls_read_register(esp_transport_handle_t t) {
    esp_transport_handle_t empty=nullptr;
    return t && __atomic_compare_exchange_n(&tlsParent,&empty,t,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
extern "C" void mvt_tls_read_unregister(esp_transport_handle_t t) {
    if(t) __atomic_compare_exchange_n(&tlsParent,&t,nullptr,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
extern "C" int __real_esp_transport_read(esp_transport_handle_t,char*,int,int);
// SDK --wrap references require a real externally callable entry point.
// The LTO build produced an entry inside websocket_task and a hardware panic.
// The pre-build rule also compiles this adapter without LTO; verify the ELF.
extern "C"
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((used, noinline, externally_visible))
#endif
int __wrap_esp_transport_read(esp_transport_handle_t t,char* buffer,int len,int timeout) {
    if(!t || t!=__atomic_load_n(&tlsParent,__ATOMIC_ACQUIRE)) return __real_esp_transport_read(t,buffer,len,timeout);
    const uint32_t started=uint32_t(esp_timer_get_time()/1000);
    unsigned retries=0;
    const int result=mvtTlsReadRetry(timeout,[&](int remaining){errno=0;return __real_esp_transport_read(t,buffer,len,remaining);},
        []{return uint32_t(esp_timer_get_time()/1000);},[]{vTaskDelay(1);},retries);
    if(retries || result==-0x6900) ESP_LOGI("MVT_TLS_READ","read retries=%u result=%d elapsed_ms=%u budget_ms=%d",retries,result,unsigned(uint32_t(esp_timer_get_time()/1000)-started),timeout);
    return result;
}
extern "C" int __real_esp_transport_write(esp_transport_handle_t,const char*,int,int);
#if MVT_WSS_NETWORK_OBSERVER
// Observe the SDK's actual poll inside ssl_write without issuing another poll.
extern "C" int __real_esp_transport_poll_write(esp_transport_handle_t, int);
extern "C" __attribute__((used, noinline, externally_visible))
int __wrap_esp_transport_poll_write(esp_transport_handle_t t, int timeout) {
    if (!t || t != __atomic_load_n(&tlsParent, __ATOMIC_ACQUIRE))
        return __real_esp_transport_poll_write(t, timeout);
    const uint32_t started = uint32_t(esp_timer_get_time()/1000);
    const int result = __real_esp_transport_poll_write(t, timeout);
    if (result <= 0) {
        const int saved = errno;
        ESP_LOGE("MVT_TLS_POLL", "write task=%s result=%d errno=%d budget_ms=%d uptime_ms=%u elapsed_ms=%u",
                 pcTaskGetName(nullptr), result, saved, timeout, unsigned(started), unsigned(uint32_t(esp_timer_get_time()/1000)-started));
        errno = saved;
    }
    return result;
}
#endif
extern "C"
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((used, noinline, externally_visible))
#endif
int __wrap_esp_transport_write(esp_transport_handle_t t,const char* buffer,int len,int timeout) {
    if(!t || t!=__atomic_load_n(&tlsParent,__ATOMIC_ACQUIRE)) return __real_esp_transport_write(t,buffer,len,timeout);
    const uint32_t started=uint32_t(esp_timer_get_time()/1000);
    unsigned retries=0;
    // mbedTLS requires identical buffer/length after WANT_WRITE or WANT_READ.
    // Stay below WS framing; never restart a header or append another frame.
    const int result=mvtTlsWriteRetry(timeout,[&](int remaining){errno=0;return __real_esp_transport_write(t,buffer,len,remaining);},
        []{return uint32_t(esp_timer_get_time()/1000);},[]{vTaskDelay(1);},retries);
#if MVT_WSS_NETWORK_OBSERVER
    const int saved = errno;
    if (result != len) {
        const uint32_t finished = uint32_t(esp_timer_get_time()/1000);
        ESP_LOGE("MVT_TLS_IO", "uptime_ms=%u task=%s bytes=%d ret=%d errno=%d elapsed_ms=%u budget_ms=%d retries=%u",
            unsigned(finished), pcTaskGetName(nullptr), len, result, saved, unsigned(finished-started), timeout, retries);
    }
#endif
    if(retries || result==-0x6880 || result==-0x6900) ESP_LOGI("MVT_TLS_WRITE","write retries=%u result=%d elapsed_ms=%u budget_ms=%d bytes=%d",retries,result,unsigned(uint32_t(esp_timer_get_time()/1000)-started),timeout,len);
#if MVT_WSS_NETWORK_OBSERVER
    errno = saved;
#endif
    return result;
}
#endif

#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
#if MVT_WSS_NETWORK_OBSERVER
unsigned mvt_tls_reserved_in_use(void);
unsigned mvt_tls_record_fallbacks(void);
#endif
bool mvt_tls_memory_init(void);
void mvt_tls_memory_set_task(void *task);
#ifdef __cplusplus
}
#endif

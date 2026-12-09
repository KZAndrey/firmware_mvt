#pragma once
void vTaskDelay(int);
inline const char *pcTaskGetName(void *) { return "test"; }

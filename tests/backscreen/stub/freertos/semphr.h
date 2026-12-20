#pragma once

typedef void *SemaphoreHandle_t;

SemaphoreHandle_t xSemaphoreCreateMutex(void);
int xSemaphoreTake(SemaphoreHandle_t handle, unsigned timeout);
int xSemaphoreGive(SemaphoreHandle_t handle);

#define pdTRUE 1

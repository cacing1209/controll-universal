#pragma once

#include "esp_log.h"
#include "sdkconfig.h"

/*
 * One serial-output switch for the whole firmware: menu "Controller" ->
 * "Verbose serial debug" (CONFIG_CONTROLLER_DEBUG_SERIAL).
 *
 * y: every DBG_LOG* below expands to the matching ESP_LOG* and the chatty tags are
 *    raised to DEBUG in app_main, so the serial port looks exactly like before.
 *
 * n: every DBG_LOG* becomes nothing at all. The call, its arguments and its format
 *    string are gone before the compiler sees them, so they cost no flash and no
 *    cycles. What is left on the serial port is only what an operator needs to
 *    commission a board: the board banner, WiFi state, the server URL and the LAN
 *    link. app_main additionally silences the ESP-IDF tags at runtime, since those
 *    log calls live in prebuilt libraries and cannot be preprocessed away here.
 *
 * Rule of thumb when adding a log line: ESP_LOG* when an operator with no serial
 * monitor attached would still want it in the one capture they take, DBG_LOG* for
 * everything you only read while chasing a bug.
 */
#if CONFIG_CONTROLLER_DEBUG_SERIAL
#define DBG_LOGE(tag, ...) ESP_LOGE(tag, __VA_ARGS__)
#define DBG_LOGW(tag, ...) ESP_LOGW(tag, __VA_ARGS__)
#define DBG_LOGI(tag, ...) ESP_LOGI(tag, __VA_ARGS__)
#define DBG_LOGD(tag, ...) ESP_LOGD(tag, __VA_ARGS__)
#else
#define DBG_LOGE(tag, ...) ((void)0)
#define DBG_LOGW(tag, ...) ((void)0)
#define DBG_LOGI(tag, ...) ((void)0)
#define DBG_LOGD(tag, ...) ((void)0)
#endif

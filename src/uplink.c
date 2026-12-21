/**
 * @file uplink.c
 * @brief Dual-channel text uplink: UART0 (USB serial) + BLE NUS/FD50 notify.
 *
 * Protocol (line based, UTF-8):
 *   T:<text>\n   ASR result -> PC pastes into focused input
 *   R:1\n / R:0\n recording start/stop
 *   S:<state>\n status text
 */
#include "uplink.h"

#include <stdio.h>
#include <string.h>

#include "tal_api.h"
#include "tal_uart.h"

/* printf/log port on T5AI is CONFIG_UART_PRINT_PORT (=UART1 on this board),
 * which is the USB-CDC the PC actually monitors. Emitting protocol lines via
 * tkl_log_output/bk_printf guarantees they reach the PC serial terminal even
 * when the dedicated UART0 pinmux is not wired to USB. */
extern void bk_printf(const char *fmt, ...);

#define UPLINK_UART   TUYA_UART_NUM_0
#define UPLINK_BAUD   115200U
#define UPLINK_TEXT_MAX 512U

static bool s_uart_ready = false;

/* Provided by ble_uplink.c (weak so serial-only builds still link). */
__attribute__((weak)) bool kg_ble_uplink_send(const uint8_t *data, uint32_t len)
{
    (void)data;
    (void)len;
    return false;
}
__attribute__((weak)) bool kg_ble_uplink_connected(void)
{
    return false;
}

OPERATE_RET kg_uplink_init(void)
{
    /* Mirror the working tuya_t5_pixel_ble bridge init: UART0 is the CH342
     * first port the PC bridge reads. It may already be opened by another
     * component, in which case tal_uart_init returns an error but the port is
     * still usable -- check get_rx_data_size and reuse it. Without this
     * fallback s_uart_ready stays false and T: lines never reach the bridge. */
    TAL_UART_CFG_T cfg = {
        .rx_buffer_size = 512,
        .open_mode      = O_BLOCK,
        .base_cfg = {
            .baudrate = UPLINK_BAUD,
            .databits = TUYA_UART_DATA_LEN_8BIT,
            .stopbits = TUYA_UART_STOP_LEN_1BIT,
            .parity   = TUYA_UART_PARITY_TYPE_NONE,
            .flowctrl = TUYA_UART_FLOWCTRL_NONE,
        },
    };
    OPERATE_RET rt = tal_uart_init(UPLINK_UART, &cfg);
    if (rt != OPRT_OK) {
        if (tal_uart_get_rx_data_size(UPLINK_UART) >= 0) {
            PR_NOTICE("kg uplink: UART0 already open, reusing for TX");
            s_uart_ready = true;
        } else {
            PR_ERR("kg uplink: UART0 init failed: %d", rt);
            s_uart_ready = false;
        }
    } else {
        s_uart_ready = true;
    }
    PR_NOTICE("kg uplink: UART0 ready=%d (%u baud)", s_uart_ready ? 1 : 0, UPLINK_BAUD);
    return s_uart_ready ? OPRT_OK : OPRT_COM_ERROR;
}

static void send_line(const char *line)
{
    if (line == NULL) {
        return;
    }
    char buf[UPLINK_TEXT_MAX + 8];
    int  len = snprintf(buf, sizeof(buf), "%s\n", line);
    if (len <= 0) {
        return;
    }
    if (len >= (int)sizeof(buf)) {
        len = (int)sizeof(buf) - 1;
        buf[len - 1] = '\n';
    }
    /* Send on ALL channels (not either/or): BLE may be "connected" to the
     * Tuya app rather than the PC bridge, so gating UART on BLE failure could
     * silently drop every line. The log/printf port is the USB-CDC the PC
     * bridge listens on, so always mirror there. */
    if (kg_ble_uplink_connected()) {
        kg_ble_uplink_send((const uint8_t *)buf, (uint32_t)len);
    }
    if (s_uart_ready) {
        tal_uart_write(UPLINK_UART, (uint8_t *)buf, (uint32_t)len);
    }
    /* Mirror to the log/printf UART (USB-CDC) unconditionally.
     * Use "%s" so a literal '%' in ASR text is never treated as a format spec. */
    bk_printf("%s", buf);
}

void kg_uplink_send_text(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }
    char line[UPLINK_TEXT_MAX + 4];
    snprintf(line, sizeof(line), "T:%s", text);
    send_line(line);
}

void kg_uplink_send_key(const char *key)
{
    if (key == NULL || key[0] == '\0') {
        return;
    }
    char line[32];
    snprintf(line, sizeof(line), "K:%s", key);
    send_line(line);
}

void kg_uplink_send_event(bool recording)
{
    send_line(recording ? "R:1" : "R:0");
}

void kg_uplink_send_status(const char *state)
{
    if (state == NULL) {
        return;
    }
    char line[64];
    snprintf(line, sizeof(line), "S:%s", state);
    send_line(line);
}

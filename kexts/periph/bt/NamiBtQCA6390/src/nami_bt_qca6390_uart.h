#ifndef _NAMI_BT_QCA6390_UART_H_
#define _NAMI_BT_QCA6390_UART_H_

#include <stdbool.h>
#include <stdint.h>

int      qca6390_uart_open(void);
void     qca6390_uart_close(void);
int      qca6390_uart_set_baud(uint32_t baud);
int      qca6390_uart_set_os(uint32_t os);
uint32_t qca6390_uart_get_os(void);
uint32_t qca6390_uart_get_baud(void);
void     qca6390_uart_set_flow(bool rts_cts);
int      qca6390_uart_drain(uint32_t ms);
void     qca6390_uart_flush(void);
int      qca6390_uart_read(uint8_t *buf, unsigned cap, unsigned *n, unsigned ms, bool nonblock);
int      qca6390_uart_write(const uint8_t *buf, unsigned n);
int      qca6390_uart_sw_ctrl(void);

#endif

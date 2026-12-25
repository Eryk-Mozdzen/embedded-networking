#include <stm32f4xx_hal.h>

#include <lwip/timeouts.h>
#include <netif/etharp.h>
#include <netif/ppp/ppp.h>
#include <netif/ppp/pppos.h>

#include "fifo.h"
#include "pppos.h"
#include "timer.h"

typedef struct {
    UART_HandleTypeDef *huart;
    fifo_t fifo_tx;
    fifo_t fifo_rx;
    timer_t timeout_tx;
    timer_t timeout_rx;
    uint8_t dma_tx_buffer[1024];
    uint8_t dma_rx_buffer[1024];
    uint8_t poll_rx_buffer[1024];
    volatile uint8_t dma_tx_ready;
    volatile uint32_t dma_rx_pos;
    ppp_pcb *ppp;
} uart_t;

extern UART_HandleTypeDef huart2;

static uart_t uart2;

static void uart_send(uart_t *uart) {
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();

    if(uart->dma_tx_ready) {
        const uint32_t len =
            fifo_read(&uart->fifo_tx, uart->dma_tx_buffer, sizeof(uart->dma_tx_buffer));
        if(len > 0) {
            uart->dma_tx_ready = 0;
            HAL_UART_Transmit_DMA(uart->huart, uart->dma_tx_buffer, len);
        }
    }

    __set_PRIMASK(primask);
}

static void uart_recv(uart_t *uart) {
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();

    const uint32_t pos = sizeof(uart->dma_rx_buffer) - __HAL_DMA_GET_COUNTER(uart->huart->hdmarx);

    if(pos != uart->dma_rx_pos) {
        if(pos > uart->dma_rx_pos) {
            fifo_write(&uart->fifo_rx, &uart->dma_rx_buffer[uart->dma_rx_pos],
                       pos - uart->dma_rx_pos);
        } else {
            fifo_write(&uart->fifo_rx, &uart->dma_rx_buffer[uart->dma_rx_pos],
                       sizeof(uart->dma_rx_buffer) - uart->dma_rx_pos);
            if(pos > 0) {
                fifo_write(&uart->fifo_rx, uart->dma_rx_buffer, pos);
            }
        }
        uart->dma_rx_pos = pos;
    }

    __set_PRIMASK(primask);
}

void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart) {
    if(huart == uart2.huart) {
        uart2.dma_tx_ready = 1;
    }
}

void HAL_UART_RxHalfCpltCallback(UART_HandleTypeDef *huart) {
    if(huart == uart2.huart) {
        timer_restart(&uart2.timeout_rx);
        uart_recv(&uart2);
    }
}

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart) {
    if(huart == uart2.huart) {
        timer_restart(&uart2.timeout_rx);
        uart_recv(&uart2);
    }
}

static void link(ppp_pcb *pcb, int err_code, void *ctx) {
    (void)pcb;
    (void)ctx;
    (void)err_code;
}

static uint32_t output(ppp_pcb *pcb, const void *data, uint32_t data_size, void *ctx) {
    (void)pcb;

    uart_t *uart = ctx;

    const uint8_t *buffer = data;
    uint32_t n;
    uint32_t total = 0;
    while(total < data_size) {
        n = fifo_write(&uart->fifo_tx, &buffer[total], data_size - total);
        if(n < (data_size - total)) {
            timer_restart(&uart->timeout_tx);
            uart_send(uart);
        }
        total += n;
    }
    return data_size;
}

static void poll(void *arg) {
    uart_t *uart = arg;

    if(timer_timeout(&uart->timeout_tx)) {
        timer_reset(&uart->timeout_tx);
        uart_send(uart);
    }

    if(timer_timeout(&uart->timeout_rx)) {
        timer_reset(&uart->timeout_rx);
        uart_recv(uart);
    }

    const uint32_t buffer_len =
        fifo_read(&uart->fifo_rx, uart->poll_rx_buffer, sizeof(uart->poll_rx_buffer));
    if(buffer_len > 0) {
        pppos_input(uart->ppp, uart->poll_rx_buffer, buffer_len);
    }

    sys_timeout(1, poll, arg);
}

static void init(uart_t *uart, UART_HandleTypeDef *huart) {
    uart->huart = huart;
    uart->dma_tx_ready = 1;
    uart->dma_rx_pos = 0;
    fifo_init(&uart->fifo_tx);
    fifo_init(&uart->fifo_rx);
    timer_init(&uart->timeout_tx, 10);
    timer_init(&uart->timeout_rx, 10);
    HAL_UART_Receive_DMA(uart->huart, uart->dma_rx_buffer, sizeof(uart->dma_rx_buffer));
}

void pppos_start(struct netif *netif) {
    init(&uart2, &huart2);

    uart2.ppp = pppos_create(netif, output, link, &uart2);
    ppp_connect(uart2.ppp, 0);

    sys_timeout(1, poll, &uart2);
}

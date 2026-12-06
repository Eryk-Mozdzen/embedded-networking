#include <string.h>

#include <stm32f4xx_hal.h>

#include <dhserver.h>
#include <tusb.h>

#include <lwip/init.h>
#include <lwip/sys.h>
#include <lwip/tcp.h>
#include <lwip/timeouts.h>
#include <netif/etharp.h>
#include <rtp_udp.h>

#include <ff.h>

#define AUDIO_I2C_ADDR    0x94
#define AUDIO_BUFFER_SIZE 3000

uint8_t tud_network_mac_address[6];
uint32_t uid[3];

extern I2C_HandleTypeDef hi2c1;
extern I2S_HandleTypeDef hi2s3;

void SystemClock_Config();
void MX_DMA_Init();
void MX_GPIO_Init();
void MX_USB_OTG_FS_PCD_Init();
void MX_I2C1_Init();
void MX_I2S3_Init();
void MX_SPI1_Init();
void MX_TIM9_Init();

static struct netif netif_data;
static int16_t audio_data[2 * AUDIO_BUFFER_SIZE];

static err_t netif_linkoutput(struct netif *netif, struct pbuf *p) {
    (void)netif;

    while(1) {
        if(!tud_ready()) {
            return ERR_USE;
        }

        if(tud_network_can_xmit(p->tot_len)) {
            tud_network_xmit(p, 0);
            return ERR_OK;
        }

        tud_task();
    }
}

static err_t netif_output(struct netif *netif, struct pbuf *p, const ip4_addr_t *addr) {
    return etharp_output(netif, p, addr);
}

static err_t netif_initialize(struct netif *netif) {
    netif->hwaddr_len = sizeof(tud_network_mac_address);
    memcpy(netif->hwaddr, tud_network_mac_address, netif->hwaddr_len);

    netif->mtu = CFG_TUD_NET_MTU;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP | NETIF_FLAG_UP;
    netif->state = NULL;
    netif->name[0] = 'E';
    netif->name[1] = 'X';
    netif->linkoutput = netif_linkoutput;
    netif->output = netif_output;

    return ERR_OK;
}

static void netif_link(struct netif *netif) {
    const bool link_up = netif_is_link_up(netif);
    tud_network_link_state(0, link_up);
}

static void rtp_recv(void *arg,
                     struct rtp_pcb *pcb,
                     const struct rtp_packet *packet,
                     const ip_addr_t *addr,
                     u16_t port) {
    (void)arg;
    (void)pcb;
    (void)addr;
    (void)port;
}

bool tud_network_recv_cb(const uint8_t *src, uint16_t size) {
    struct netif *netif = &netif_data;

    if(size) {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, size, PBUF_POOL);

        if(p == NULL) {
            return false;
        }

        pbuf_take(p, src, size);

        if(netif->input(p, netif) != ERR_OK) {
            pbuf_free(p);
        }

        tud_network_recv_renew();
    }

    return true;
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg) {
    (void)arg;

    struct pbuf *p = ref;

    return pbuf_copy_partial(p, dst, p->tot_len, 0);
}

void OTG_FS_IRQHandler() {
    tud_int_handler(0);
}

static void cs43l22_write(uint8_t reg, uint8_t value) {
    HAL_I2C_Mem_Write(&hi2c1, AUDIO_I2C_ADDR, reg, 1, &value, sizeof(value), HAL_MAX_DELAY);
}

static void cs43l22_init() {
    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_4, GPIO_PIN_SET);

    cs43l22_write(0x04, 0xaf);
    cs43l22_write(0x06, 0x07);
    cs43l22_write(0x02, 0x9e);

    HAL_I2S_Transmit_DMA(&hi2s3, (uint16_t *)audio_data, 2 * AUDIO_BUFFER_SIZE);
}

void HAL_I2S_TxHalfCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s3) {
        // for(int i = 0; i < AUDIO_BUFFER_SIZE / 2; i++) {
        //     int16_t value = ((i % 30) >= 10) ? 32000 : -32000;
        //     audio_data[i * 2] = value;
        //     audio_data[i * 2 + 1] = value;
        // }
    }
}

void HAL_I2S_TxCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s3) {
        // for(int i = AUDIO_BUFFER_SIZE / 2; i < AUDIO_BUFFER_SIZE; i++) {
        //     int16_t value = ((i % 20) >= 10) ? 32000 : -32000;
        //     audio_data[i * 2] = value;
        //     audio_data[i * 2 + 1] = value;
        // }
    }
}

int main() {
    HAL_Init();
    SystemClock_Config();
    MX_DMA_Init();
    MX_GPIO_Init();
    MX_USB_OTG_FS_PCD_Init();
    MX_I2C1_Init();
    MX_I2S3_Init();
    MX_SPI1_Init();
    MX_TIM9_Init();

    uid[0] = HAL_GetUIDw0();
    uid[1] = HAL_GetUIDw1();
    uid[2] = HAL_GetUIDw2();

    tud_network_mac_address[0] = ((uint8_t *)uid)[0];
    tud_network_mac_address[1] = ((uint8_t *)uid)[1];
    tud_network_mac_address[2] = ((uint8_t *)uid)[2];
    tud_network_mac_address[3] = ((uint8_t *)uid)[3];
    tud_network_mac_address[4] = ((uint8_t *)uid)[4];
    tud_network_mac_address[5] = ((uint8_t *)uid)[5];

    const tusb_rhport_init_t dev_init = {
        .role = TUSB_ROLE_DEVICE,
        .speed = TUSB_SPEED_FULL,
    };

    tusb_init(0, &dev_init);

    lwip_init();

    struct netif *netif = &netif_data;

    const ip4_addr_t ipaddr = IPADDR4_INIT_BYTES(192, 168, 8, 1);
    const ip4_addr_t netmask = IPADDR4_INIT_BYTES(255, 255, 255, 0);

    netif_add(netif, &ipaddr, &netmask, NULL, NULL, netif_initialize, ethernet_input);
    netif_set_default(netif);
    netif_set_link_callback(netif, netif_link);
    netif_set_link_up(netif);
    while(!netif_is_up(netif)) {
    }

    dhcp_entry_t dhcp_entries[] = {
        {{0}, IPADDR4_INIT_BYTES(192, 168, 8, 2), 24 * 60 * 60},
    };

    const dhcp_config_t dhcp_config = {
        .router = IPADDR4_INIT_BYTES(0, 0, 0, 0),
        .port = 67,
        .dns = IPADDR4_INIT_BYTES(0, 0, 0, 0),
        .domain = NULL,
        .entries = dhcp_entries,
        .num_entry = TU_ARRAY_SIZE(dhcp_entries),
    };

    while(dhserv_init(&dhcp_config) != ERR_OK) {
    }

    cs43l22_init();

    struct rtp_pcb rtp;
    rtp_init(&rtp, rtp_recv, NULL);
    rtp_bind(&rtp, IP_ADDR_ANY, 5004);

    while(1) {
        tud_task();
        sys_check_timeouts();
    }

    return 0;
}

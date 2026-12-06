#include <radioberry/w5500.h>

#include "wizchip_conf.h"
#include "wizchip_spi.h"
#include "socket.h"
#include "dhcp.h"

#include "pico/time.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#define W5500_DHCP_SOCKET       1u
#define W5500_DHCP_BUFFER_SIZE  548u
#define W5500_DHCP_TIMEOUT_MS   30000u

static uint8_t dhcp_buffer[W5500_DHCP_BUFFER_SIZE];
static bool dhcp_active;
static uint64_t dhcp_last_tick_us;

static void w5500_dhcp_tick(void)
{
    uint64_t now_us = time_us_64();
    while (now_us - dhcp_last_tick_us >= 1000000u) {
        DHCP_time_handler();
        dhcp_last_tick_us += 1000000u;
    }
}

bool w5500_network_init(const w5500_network_config_t *config)
{
    if (config == NULL) {
        return false;
    }

    wiz_NetInfo net_info = {0};
    memcpy(net_info.mac, config->mac, sizeof(net_info.mac));
    memcpy(net_info.ip, config->ip, sizeof(net_info.ip));
    memcpy(net_info.sn, config->subnet, sizeof(net_info.sn));
    memcpy(net_info.gw, config->gateway, sizeof(net_info.gw));
    memcpy(net_info.dns, config->dns, sizeof(net_info.dns));
    net_info.dhcp = config->use_dhcp ? NETINFO_DHCP : NETINFO_STATIC;

    wizchip_spi_initialize();
    wizchip_cris_initialize();
    wizchip_reset();
    wizchip_initialize();
    wizchip_check();
    network_initialize(net_info);

    if (config->use_dhcp) {
        uint8_t phy_link = PHY_LINK_OFF;
        (void)ctlwizchip(CW_GET_PHYLINK, &phy_link);
        printf("DHCP: lease aanvragen (link=%s, socket=%u, tx=%uKB, rx=%uKB)...\n",
               phy_link == PHY_LINK_ON ? "up" : "down",
               (unsigned)W5500_DHCP_SOCKET,
               (unsigned)getSn_TXBUF_SIZE(W5500_DHCP_SOCKET),
               (unsigned)getSn_RXBUF_SIZE(W5500_DHCP_SOCKET));
        DHCP_init(W5500_DHCP_SOCKET, dhcp_buffer);
        dhcp_last_tick_us = time_us_64();
        uint64_t deadline_us = dhcp_last_tick_us +
                               (uint64_t)W5500_DHCP_TIMEOUT_MS * 1000u;
        uint64_t diagnostic_us = dhcp_last_tick_us;

        while (time_us_64() < deadline_us) {
            w5500_dhcp_tick();
            uint8_t state = DHCP_run();
            if (state == DHCP_IP_ASSIGN || state == DHCP_IP_CHANGED ||
                state == DHCP_IP_LEASED) {
                dhcp_active = true;
                printf("DHCP: lease ontvangen\n");
                print_network_information(net_info);
                return true;
            }
            uint64_t now_us = time_us_64();
            if (now_us - diagnostic_us >= 1000000u) {
                printf("DHCP: state=%u socket_status=0x%02x rx=%u\n",
                       (unsigned)state,
                       (unsigned)getSn_SR(W5500_DHCP_SOCKET),
                       (unsigned)getSn_RX_RSR(W5500_DHCP_SOCKET));
                diagnostic_us = now_us;
            }
            sleep_ms(10u);
        }

        printf("DHCP: geen lease, statisch fallback-adres gebruiken\n");
        DHCP_stop();
        net_info.dhcp = NETINFO_STATIC;
        network_initialize(net_info);
    }

    print_network_information(net_info);
    return true;
}

void w5500_network_poll(void)
{
    if (!dhcp_active) {
        return;
    }

    w5500_dhcp_tick();
    (void)DHCP_run();
}


int w5500_udp_open(uint8_t sock, uint16_t port)
{
    int8_t ret;

    close(sock);

    ret = socket(sock, Sn_MR_UDP, port, 0);

    if (ret != sock) {
        return -1;
    }

    return 0;
}

uint16_t w5500_udp_recvfrom(
    uint8_t sock,
    uint8_t *buffer,
    uint16_t max_len,
    uint8_t remote_ip[4],
    uint16_t *remote_port
) {
    int32_t ret;
    ret = recvfrom(sock, buffer, max_len, remote_ip, remote_port);

    if (ret < 0) {
        return 0;
    }

    return (uint16_t)ret;
}   

int w5500_udp_sendto(
    uint8_t sock,
    const uint8_t *buffer,
    uint16_t len,
    const uint8_t remote_ip[4],
    uint16_t remote_port
) {
    int32_t ret;
    /* ioLibrary's API is not const-correct; sendto does not modify these. */
    ret = sendto(sock,
                 (uint8_t *)buffer,
                 len,
                 (uint8_t *)remote_ip,
                 remote_port);

    if (ret < 0) {
        return -1;
    }

    return 0;
}

static int transport_open(void *context, uint16_t local_port)
{
    w5500_udp_t *udp = context;
    udp->local_port = local_port;
    udp->send_pending = false;
    udp->dest_set = false;
    return w5500_udp_open(udp->socket, local_port);
}

/* Wait for the SEND issued by the previous transport_send(). Returns false
   when it timed out (no ARP answer from the destination). */
static bool transport_send_wait(w5500_udp_t *udp)
{
    if (!udp->send_pending) {
        return true;
    }
    uint8_t ir;
    while (((ir = getSn_IR(udp->socket)) & (Sn_IR_SENDOK | Sn_IR_TIMEOUT)) == 0) {
    }
    setSn_IR(udp->socket, (Sn_IR_SENDOK | Sn_IR_TIMEOUT));
    udp->send_pending = false;
    return (ir & Sn_IR_SENDOK) != 0;
}

static int32_t transport_receive(void *context,
                                 uint8_t *buffer,
                                 size_t capacity,
                                 net_endpoint_t *source)
{
    w5500_udp_t *udp = context;
    if (udp == NULL || buffer == NULL || source == NULL) {
        return -1;
    }
    uint16_t available = getSn_RX_RSR(udp->socket);
    if (available == 0u) {
        return 0;
    }
    if (capacity > UINT16_MAX) {
        capacity = UINT16_MAX;
    }
    if (available > capacity) {
        available = (uint16_t)capacity;
    }

    return (int32_t)w5500_udp_recvfrom(udp->socket,
                                       buffer,
                                       available,
                                       source->ip,
                                       &source->port);
}

static int32_t transport_send(void *context,
                              const uint8_t *buffer,
                              size_t length,
                              const net_endpoint_t *destination)
{
    w5500_udp_t *udp = context;
    if (udp == NULL || buffer == NULL || destination == NULL || length == 0u ||
        length > getSn_TxMAX(udp->socket)) {
        return -1;
    }
    const uint8_t sn = udp->socket;
    const uint16_t len = (uint16_t)length;

    /* WIZnet sendto() waits for SEND_OK after every packet, i.e. until the
       frame has left on the wire (~90 us for a 1032-byte P1 packet). Here the
       packet is first written to the free part of the TX buffer, beyond
       Sn_TX_WR, while the previous one is still being sent; only then do we
       wait for its SEND_OK and issue the next SEND. */
    while (getSn_TX_FSR(sn) < len) {
    }
    if (!udp->send_pending) {
        udp->tx_wr = getSn_TX_WR(sn);
    }
    uint32_t addr = ((uint32_t)udp->tx_wr << 8) + (WIZCHIP_TXBUF_BLOCK(sn) << 3);
    WIZCHIP_WRITE_BUF(addr, (uint8_t *)buffer, len);

    if (!transport_send_wait(udp)) {
        /* The previous packet was not delivered and its data is still in the
           buffer; reopen the socket so it is not sent along with this one. */
        (void)w5500_udp_open(sn, udp->local_port);
        udp->dest_set = false;
        return -1;
    }

    if (!udp->dest_set || memcmp(udp->dest_ip, destination->ip, 4) != 0 ||
        udp->dest_port != destination->port) {
        memcpy(udp->dest_ip, destination->ip, 4);
        udp->dest_port = destination->port;
        udp->dest_set = true;
        setSn_DIPR(sn, udp->dest_ip);
        setSn_DPORT(sn, udp->dest_port);
    }

    udp->tx_wr += len;
    setSn_TX_WR(sn, udp->tx_wr);
    setSn_CR(sn, Sn_CR_SEND);
    while (getSn_CR(sn)) {
    }
    udp->send_pending = true;
    return (int32_t)len;
}

void w5500_udp_transport_init(w5500_udp_t *udp,
                              uint8_t socket,
                              net_datagram_t *transport)
{
    if (udp == NULL || transport == NULL) {
        return;
    }

    memset(udp, 0, sizeof(*udp));
    udp->socket = socket;
    transport->context = udp;
    transport->open = transport_open;
    transport->receive = transport_receive;
    transport->send = transport_send;
}

// end of source file w5500_udp.c

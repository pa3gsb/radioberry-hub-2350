/*
 * iperf_w5500: W5500 throughput test, compatible with iperf 2 on the PC.
 *
 * Uses the same SPI, socket and buffer setup as protocol1_w5500 (socket 0,
 * 8 KB TX/RX; DHCP on socket 1), without the FPGA or the radio, so the
 * result is the network path alone.
 *
 * Commands (USB serial, end with Enter):
 *   u  [ip] [sec] [mbps] [len]   UDP board -> PC   (PC: iperf -s -u -i 1)
 *   p1 [ip] [slices] [khz] [sec] Protocol 1 stream, 1032-byte UDP packets
 *   t  [ip] [sec] [len]          TCP board -> PC   (PC: iperf -s -i 1)
 *   udp                          UDP server 5001   (PC: iperf -c <board> -u -b 40M -i 1)
 *   tcp                          TCP server 5001   (PC: iperf -c <board> -i 1)
 *   help
 * [ip] may be left out after the PC has contacted the board once.
 * mbps 0 = as fast as possible. Type q during a send test to stop.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"

#include <radioberry/w5500.h>

#include "wizchip_conf.h"
#include "socket.h"
#include "w5500.h"

#ifndef RB_SYS_CLK_KHZ
#define RB_SYS_CLK_KHZ 150000u
#endif

#define IPERF_PORT        5001u
#define IPERF_SOCKET      0u
#define LOCAL_UDP_PORT    50001u
#define LOCAL_TCP_PORT    50002u
#define UDP_MAX_PAYLOAD   1472u
#define TCP_MAX_CHUNK     4096u
#define UDP_HEADER_LEN    16u     /* iperf 2 UDP_datagram: id, tv_sec, tv_usec, id2 */
#define RX_IDLE_END_US    2000000u

/* Static link-local address for a direct cable to the PC: Windows gives its
   adapter a 169.254.x.x address when no DHCP server answers, so no PC setup
   is needed. */
static const w5500_network_config_t network_config = {
    .mac = {0x00, 0x08, 0xDC, 0x12, 0x34, 0x56},
    .ip = {169, 254, 100, 43},
    .subnet = {255, 255, 0, 0},
    .gateway = {0, 0, 0, 0},
    .dns = {0, 0, 0, 0},
    .use_dhcp = false
};

typedef enum { SERVER_UDP, SERVER_TCP } server_mode_t;

static uint8_t buffer[TCP_MAX_CHUNK];
static uint8_t peer_ip[4];
static bool peer_known;
static server_mode_t server_mode = SERVER_UDP;

/* ---------------------------------------------------------------- helpers */

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static bool parse_ip(const char *s, uint8_t ip[4])
{
    unsigned a, b, c, d;
    char tail;
    if (s == NULL || sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 ||
        a > 255u || b > 255u || c > 255u || d > 255u) {
        return false;
    }
    ip[0] = (uint8_t)a; ip[1] = (uint8_t)b; ip[2] = (uint8_t)c; ip[3] = (uint8_t)d;
    return true;
}

static void remember_peer(const uint8_t ip[4])
{
    memcpy(peer_ip, ip, 4);
    peer_known = true;
}

static bool abort_requested(void)
{
    int c = getchar_timeout_us(0);
    return c == 'q' || c == 'Q';
}

static double mbit(uint64_t bytes, uint64_t us)
{
    return us ? (double)bytes * 8.0 / (double)us : 0.0;
}

typedef struct {
    uint64_t start_us;
    uint64_t last_us;
    uint64_t bytes;
    uint64_t last_bytes;
    uint32_t packets;
    uint32_t last_packets;
    uint32_t errors;
    uint64_t call_us_sum;     /* time spent inside sendto()/send() */
    uint32_t call_us_max;
    uint32_t calls;
} tx_stats_t;

static void tx_stats_init(tx_stats_t *s, uint64_t now)
{
    memset(s, 0, sizeof(*s));
    s->start_us = now;
    s->last_us = now;
}

static void tx_stats_add(tx_stats_t *s, uint32_t bytes, uint32_t call_us)
{
    s->bytes += bytes;
    s->packets++;
    s->call_us_sum += call_us;
    s->calls++;
    if (call_us > s->call_us_max) {
        s->call_us_max = call_us;
    }
}

static void tx_stats_interval(tx_stats_t *s, uint64_t now, bool force)
{
    if (!force && now - s->last_us < 1000000u) {
        return;
    }
    uint64_t dt = now - s->last_us;
    printf("[%5.1f s] %7.2f Mbit/s  %6lu pkt/s  call avg %4lu us max %5lu us  fouten %lu\n",
           (double)(now - s->start_us) / 1e6,
           mbit(s->bytes - s->last_bytes, dt),
           (unsigned long)((uint64_t)(s->packets - s->last_packets) * 1000000u / (dt ? dt : 1u)),
           (unsigned long)(s->calls ? s->call_us_sum / s->calls : 0u),
           (unsigned long)s->call_us_max,
           (unsigned long)s->errors);
    s->last_us = now;
    s->last_bytes = s->bytes;
    s->last_packets = s->packets;
    s->call_us_sum = 0;
    s->call_us_max = 0;
    s->calls = 0;
}

static void tx_stats_total(const tx_stats_t *s, uint64_t now, const char *what)
{
    printf("%s totaal: %.2f MB in %.2f s = %.2f Mbit/s, %lu pakketten, %lu fouten\n",
           what, (double)s->bytes / 1e6, (double)(now - s->start_us) / 1e6,
           mbit(s->bytes, now - s->start_us),
           (unsigned long)s->packets, (unsigned long)s->errors);
}

/* ------------------------------------------- pipelined UDP send (no wait) */

/* WIZnet sendto() waits for SEND_OK after every packet, i.e. until the frame
   has left on the wire (~90 us for 1032 bytes at 100 Mbit/s). This sender
   writes the next packet into the free part of the TX buffer first, without
   touching Sn_TX_WR, and waits for the previous SEND_OK only just before it
   issues the next SEND. The SPI write then overlaps the wire time. */
typedef struct {
    uint8_t sn;
    uint16_t wr;          /* shadow of Sn_TX_WR */
    bool pending;         /* a SEND has been issued and not confirmed yet */
} pipe_tx_t;

static bool send_pipelined = true;

static void pipe_begin(pipe_tx_t *p, uint8_t sn, const uint8_t ip[4], uint16_t port)
{
    uint8_t dip[4];
    memcpy(dip, ip, 4);
    p->sn = sn;
    p->pending = false;
    setSn_DIPR(sn, dip);
    setSn_DPORT(sn, port);
    setSn_IR(sn, (Sn_IR_SENDOK | Sn_IR_TIMEOUT));
    p->wr = getSn_TX_WR(sn);
}

/* Returns false when the previous packet timed out (no ARP answer). */
static bool pipe_wait(pipe_tx_t *p)
{
    if (!p->pending) {
        return true;
    }
    uint8_t ir;
    while (((ir = getSn_IR(p->sn)) & (Sn_IR_SENDOK | Sn_IR_TIMEOUT)) == 0) {
    }
    setSn_IR(p->sn, (Sn_IR_SENDOK | Sn_IR_TIMEOUT));
    p->pending = false;
    return (ir & Sn_IR_SENDOK) != 0;
}

static int32_t pipe_send(pipe_tx_t *p, uint8_t *data, uint16_t len)
{
    /* Room for this packet next to the one still on its way out. */
    while (getSn_TX_FSR(p->sn) < len) {
    }
    uint32_t addr = ((uint32_t)p->wr << 8) + (WIZCHIP_TXBUF_BLOCK(p->sn) << 3);
    WIZCHIP_WRITE_BUF(addr, data, len);

    if (!pipe_wait(p)) {
        return SOCKERR_TIMEOUT;
    }
    p->wr += len;
    setSn_TX_WR(p->sn, p->wr);
    setSn_CR(p->sn, Sn_CR_SEND);
    while (getSn_CR(p->sn)) {
    }
    p->pending = true;
    return len;
}

/* ------------------------------------------------------------ UDP sender */

/* interval_ns 0 = as fast as possible. */
static void udp_send_test(const uint8_t ip[4], uint16_t len, uint64_t interval_ns,
                          uint32_t seconds)
{
    if (len < UDP_HEADER_LEN) len = UDP_HEADER_LEN;
    if (len > UDP_MAX_PAYLOAD) len = UDP_MAX_PAYLOAD;

    close(IPERF_SOCKET);
    if (socket(IPERF_SOCKET, Sn_MR_UDP, LOCAL_UDP_PORT, 0) != IPERF_SOCKET) {
        printf("UDP socket openen mislukt\n");
        return;
    }

    printf("UDP naar %u.%u.%u.%u:%u, %u bytes, %lu s, %s, %s\n",
           ip[0], ip[1], ip[2], ip[3], IPERF_PORT, len, (unsigned long)seconds,
           interval_ns ? "vaste rate" : "zo snel mogelijk",
           send_pipelined ? "pipeline (zonder wachten)" : "WIZnet sendto");

    memset(buffer, 0, len);
    uint8_t dest[4];
    memcpy(dest, ip, 4);
    pipe_tx_t pipe;
    if (send_pipelined) {
        pipe_begin(&pipe, IPERF_SOCKET, dest, IPERF_PORT);
    }

    tx_stats_t st;
    uint64_t now = time_us_64();
    tx_stats_init(&st, now);
    const uint64_t end_us = now + (uint64_t)seconds * 1000000u;
    uint64_t next_ns = now * 1000u;
    int32_t seq = 0;

    while ((now = time_us_64()) < end_us) {
        if (interval_ns) {
            if (now * 1000u < next_ns) {
                continue;
            }
            /* Do not burst to catch up after a long stall. */
            if (now * 1000u > next_ns + 100000000u) {
                next_ns = now * 1000u;
            }
            next_ns += interval_ns;
        }

        put_be32(&buffer[0], (uint32_t)seq);
        put_be32(&buffer[4], (uint32_t)(now / 1000000u));
        put_be32(&buffer[8], (uint32_t)(now % 1000000u));
        put_be32(&buffer[12], 0u);

        uint32_t t0 = time_us_32();
        int32_t r = send_pipelined ? pipe_send(&pipe, buffer, len)
                                   : sendto(IPERF_SOCKET, buffer, len, dest, IPERF_PORT);
        uint32_t dt = time_us_32() - t0;
        if (r < 0) {
            st.errors++;
            if (seq == 0) {
                printf("sendto fout %ld (ARP/route naar PC?), test gestopt\n", (long)r);
                return;
            }
        } else {
            tx_stats_add(&st, len, dt);
        }
        seq++;

        tx_stats_interval(&st, time_us_64(), false);
        if ((seq & 63) == 0 && abort_requested()) {
            printf("afgebroken\n");
            break;
        }
    }
    if (send_pipelined) {
        (void)pipe_wait(&pipe);   /* sendto() below expects no pending SEND */
    }
    now = time_us_64();
    tx_stats_interval(&st, now, true);

    /* iperf 2 end of test: negative sequence number, repeated until the
       server answers (it then prints its report with loss and jitter). */
    bool acked = false;
    for (int i = 0; i < 10 && !acked; i++) {
        put_be32(&buffer[0], (uint32_t)(-seq));
        (void)sendto(IPERF_SOCKET, buffer, len, dest, IPERF_PORT);
        uint64_t wait_end = time_us_64() + 250000u;
        while (time_us_64() < wait_end) {
            if (getSn_RX_RSR(IPERF_SOCKET) > 0) {
                uint8_t from[4];
                uint16_t port;
                (void)recvfrom(IPERF_SOCKET, buffer, sizeof(buffer), from, &port);
                acked = true;
                break;
            }
        }
    }
    tx_stats_total(&st, now, "UDP");
    printf(acked ? "iperf-server heeft het einde bevestigd: verlies en jitter staan op de PC\n"
                 : "geen bevestiging van de iperf-server (draait 'iperf -s -u'?)\n");
    close(IPERF_SOCKET);
}

/* ------------------------------------------------------------ TCP sender */

static void tcp_send_test(const uint8_t ip[4], uint16_t len, uint32_t seconds)
{
    if (len == 0u || len > TCP_MAX_CHUNK) len = TCP_MAX_CHUNK;

    close(IPERF_SOCKET);
    if (socket(IPERF_SOCKET, Sn_MR_TCP, LOCAL_TCP_PORT, 0) != IPERF_SOCKET) {
        printf("TCP socket openen mislukt\n");
        return;
    }
    uint8_t dest[4];
    memcpy(dest, ip, 4);
    printf("TCP verbinden met %u.%u.%u.%u:%u ...\n", ip[0], ip[1], ip[2], ip[3], IPERF_PORT);
    int8_t c = connect(IPERF_SOCKET, dest, IPERF_PORT);
    if (c != SOCK_OK) {
        printf("verbinden mislukt (%d), draait 'iperf -s' op de PC?\n", (int)c);
        close(IPERF_SOCKET);
        return;
    }
    printf("verbonden, %u bytes per send(), %lu s\n", len, (unsigned long)seconds);

    memset(buffer, 0, len);   /* zero iperf client header: no options */

    tx_stats_t st;
    uint64_t now = time_us_64();
    tx_stats_init(&st, now);
    const uint64_t end_us = now + (uint64_t)seconds * 1000000u;
    uint32_t n = 0;

    while ((now = time_us_64()) < end_us) {
        uint32_t t0 = time_us_32();
        int32_t r = send(IPERF_SOCKET, buffer, len);
        uint32_t dt = time_us_32() - t0;
        if (r <= 0) {
            st.errors++;
            printf("send fout %ld, verbinding weg\n", (long)r);
            break;
        }
        tx_stats_add(&st, (uint32_t)r, dt);
        tx_stats_interval(&st, time_us_64(), false);
        if ((++n & 15u) == 0 && abort_requested()) {
            printf("afgebroken\n");
            break;
        }
    }
    now = time_us_64();
    tx_stats_interval(&st, now, true);
    tx_stats_total(&st, now, "TCP");
    disconnect(IPERF_SOCKET);
    close(IPERF_SOCKET);
}

/* --------------------------------------------------------------- servers */

typedef struct {
    bool active;
    uint64_t start_us;
    uint64_t last_rx_us;
    uint64_t last_report_us;
    uint64_t bytes;
    uint64_t last_bytes;
    uint32_t packets;
    uint32_t lost;
    uint32_t last_lost;
    uint32_t out_of_order;
    int32_t expected;
    uint64_t recv_us_sum;     /* time inside recvfrom(), this interval */
    uint32_t recv_us_max;
    uint32_t recv_calls;
    uint64_t busy_since_us;   /* time spent outside the receive loop */
    uint64_t other_us_sum;
} rx_session_t;

static rx_session_t rx;

static void rx_begin(uint64_t now)
{
    memset(&rx, 0, sizeof(rx));
    rx.active = true;
    rx.start_us = now;
    rx.last_rx_us = now;
    rx.last_report_us = now;
}

static void rx_report(uint64_t now, bool udp)
{
    uint64_t dt = now - rx.last_report_us;
    if (udp) {
        printf("[%5.1f s] %7.2f Mbit/s  verloren %4lu  recvfrom avg %4lu us max %5lu us  buiten lus %3lu %%\n",
               (double)(now - rx.start_us) / 1e6,
               mbit(rx.bytes - rx.last_bytes, dt),
               (unsigned long)(rx.lost - rx.last_lost),
               (unsigned long)(rx.recv_calls ? rx.recv_us_sum / rx.recv_calls : 0u),
               (unsigned long)rx.recv_us_max,
               (unsigned long)(dt ? rx.other_us_sum * 100u / dt : 0u));
        rx.recv_us_sum = 0;
        rx.recv_us_max = 0;
        rx.recv_calls = 0;
        rx.other_us_sum = 0;
    } else {
        printf("[%5.1f s] %7.2f Mbit/s\n",
               (double)(now - rx.start_us) / 1e6, mbit(rx.bytes - rx.last_bytes, dt));
    }
    rx.last_report_us = now;
    rx.last_bytes = rx.bytes;
    rx.last_lost = rx.lost;
}

static void rx_end(uint64_t end_us, bool udp)
{
    uint64_t dur = end_us - rx.start_us;
    if (udp) {
        uint32_t total = rx.packets + rx.lost;
        printf("UDP ontvangen: %.2f MB in %.2f s = %.2f Mbit/s, %lu/%lu verloren (%.2f %%), %lu buiten volgorde\n",
               (double)rx.bytes / 1e6, (double)dur / 1e6, mbit(rx.bytes, dur),
               (unsigned long)rx.lost, (unsigned long)total,
               total ? 100.0 * (double)rx.lost / (double)total : 0.0,
               (unsigned long)rx.out_of_order);
    } else {
        printf("TCP ontvangen: %.2f MB in %.2f s = %.2f Mbit/s\n",
               (double)rx.bytes / 1e6, (double)dur / 1e6, mbit(rx.bytes, dur));
    }
    rx.active = false;
}

static void udp_server_poll(void)
{
    if (getSn_SR(IPERF_SOCKET) != SOCK_UDP) {
        close(IPERF_SOCKET);
        socket(IPERF_SOCKET, Sn_MR_UDP, IPERF_PORT, 0);
        return;
    }

    uint64_t now = time_us_64();
    if (rx.active && rx.busy_since_us) {
        rx.other_us_sum += now - rx.busy_since_us;   /* serial, DHCP, main loop */
    }
    while (getSn_RX_RSR(IPERF_SOCKET) > 0) {
        uint8_t from[4];
        uint16_t port;
        uint32_t t0 = time_us_32();
        int32_t n = recvfrom(IPERF_SOCKET, buffer, UDP_MAX_PAYLOAD, from, &port);
        uint32_t t_recv = time_us_32() - t0;
        if (n < (int32_t)UDP_HEADER_LEN) {
            continue;
        }
        rx.recv_us_sum += t_recv;
        rx.recv_calls++;
        if (t_recv > rx.recv_us_max) rx.recv_us_max = t_recv;
        now = time_us_64();
        int32_t id = (int32_t)get_be32(buffer);

        if (id < 0) {
            /* Client finished: answer with a short datagram so iperf stops
               retrying (it prints the client-side summary). */
            if (rx.active) {
                rx_report(now, true);
                rx_end(now, true);
            }
            (void)sendto(IPERF_SOCKET, buffer, UDP_HEADER_LEN, from, port);
            continue;
        }

        if (!rx.active || id == 0) {
            if (rx.active) rx_end(rx.last_rx_us, true);
            rx_begin(now);
            rx.expected = id;   /* iperf versions start at 0 or 1 */
            remember_peer(from);
            printf("UDP-test van %u.%u.%u.%u:%u\n", from[0], from[1], from[2], from[3], port);
        }
        rx.bytes += (uint32_t)n;
        rx.packets++;
        rx.last_rx_us = now;
        if (id > rx.expected) {
            rx.lost += (uint32_t)(id - rx.expected);
            rx.expected = id + 1;
        } else if (id < rx.expected) {
            rx.out_of_order++;
            if (rx.lost) rx.lost--;
        } else {
            rx.expected = id + 1;
        }
    }

    if (rx.active) {
        if (now - rx.last_report_us >= 1000000u) {
            rx_report(now, true);
        }
        if (time_us_64() - rx.last_rx_us > RX_IDLE_END_US) {
            printf("(geen einde-pakket ontvangen)\n");
            rx_end(rx.last_rx_us, true);
        }
    }
    rx.busy_since_us = rx.active ? time_us_64() : 0u;
}

/* Raw W5500 SPI speed: single register reads and 1 KB burst reads from the
   socket 0 RX buffer (reading the buffer does not move any pointer). */
static void spi_benchmark(void)
{
    const uint32_t reg_n = 1000u, burst_n = 200u, burst_len = 1024u;
    volatile uint8_t sink = 0;

    uint32_t t0 = time_us_32();
    for (uint32_t i = 0; i < reg_n; i++) {
        sink ^= WIZCHIP_READ(VERSIONR);
    }
    uint32_t reg_us = time_us_32() - t0;

    uint32_t addr = (0u << 8) + (WIZCHIP_RXBUF_BLOCK(IPERF_SOCKET) << 3);
    t0 = time_us_32();
    for (uint32_t i = 0; i < burst_n; i++) {
        WIZCHIP_READ_BUF(addr, buffer, (uint16_t)burst_len);
    }
    uint32_t burst_us = time_us_32() - t0;

    t0 = time_us_32();
    for (uint32_t i = 0; i < burst_n; i++) {
        WIZCHIP_WRITE_BUF((0u << 8) + (WIZCHIP_TXBUF_BLOCK(IPERF_SOCKET) << 3),
                          buffer, (uint16_t)burst_len);
    }
    uint32_t wburst_us = time_us_32() - t0;
    (void)sink;

#ifdef USE_SPI_DMA
    const char *mode = "DMA";
#else
    const char *mode = "CPU";
#endif
    printf("SPI-benchmark (%s): register lezen %.2f us, 1 KB lezen %lu us (%.1f Mbit/s), "
           "1 KB schrijven %lu us (%.1f Mbit/s)\n",
           mode, (double)reg_us / reg_n,
           (unsigned long)(burst_us / burst_n), mbit((uint64_t)burst_len * burst_n, burst_us),
           (unsigned long)(wburst_us / burst_n), mbit((uint64_t)burst_len * burst_n, wburst_us));
}

static void tcp_server_poll(void)
{
    uint64_t now = time_us_64();
    switch (getSn_SR(IPERF_SOCKET)) {
    case SOCK_ESTABLISHED: {
        if (!rx.active) {
            uint8_t from[4];
            getSn_DIPR(IPERF_SOCKET, from);
            rx_begin(now);
            remember_peer(from);
            printf("TCP-verbinding van %u.%u.%u.%u\n", from[0], from[1], from[2], from[3]);
        }
        uint16_t avail;
        while ((avail = getSn_RX_RSR(IPERF_SOCKET)) > 0) {
            int32_t n = recv(IPERF_SOCKET, buffer,
                             avail > sizeof(buffer) ? (uint16_t)sizeof(buffer) : avail);
            if (n <= 0) break;
            rx.bytes += (uint32_t)n;
            rx.last_rx_us = time_us_64();
        }
        now = time_us_64();
        if (now - rx.last_report_us >= 1000000u) {
            rx_report(now, false);
        }
        break;
    }
    case SOCK_CLOSE_WAIT: {
        uint16_t avail;
        while ((avail = getSn_RX_RSR(IPERF_SOCKET)) > 0) {
            int32_t n = recv(IPERF_SOCKET, buffer,
                             avail > sizeof(buffer) ? (uint16_t)sizeof(buffer) : avail);
            if (n <= 0) break;
            rx.bytes += (uint32_t)n;
            rx.last_rx_us = time_us_64();
        }
        if (rx.active) {
            rx_report(rx.last_rx_us, false);
            rx_end(rx.last_rx_us, false);
        }
        disconnect(IPERF_SOCKET);
        break;
    }
    case SOCK_INIT:
        listen(IPERF_SOCKET);
        break;
    case SOCK_LISTEN:
        break;
    case SOCK_CLOSED:
        socket(IPERF_SOCKET, Sn_MR_TCP, IPERF_PORT, 0);
        break;
    default:
        break;
    }
}

static void start_server(server_mode_t mode)
{
    close(IPERF_SOCKET);
    rx.active = false;
    server_mode = mode;
    if (mode == SERVER_UDP) {
        socket(IPERF_SOCKET, Sn_MR_UDP, IPERF_PORT, 0);
        printf("UDP-server op poort %u. PC: iperf -c <board> -u -b 40M -i 1\n", IPERF_PORT);
    } else {
        socket(IPERF_SOCKET, Sn_MR_TCP, IPERF_PORT, 0);
        listen(IPERF_SOCKET);
        printf("TCP-server op poort %u. PC: iperf -c <board> -i 1\n", IPERF_PORT);
    }
}

/* -------------------------------------------------------------- commands */

static void print_help(void)
{
    printf("\nCommando's:\n"
           "  u  [ip] [sec=10] [mbps=0] [len=1470]  UDP board->PC  (PC: iperf -s -u -i 1)\n"
           "  p1 [ip] [slices=2] [khz=192] [sec=10] P1-stroom: 1032 bytes, rate van N slices\n"
           "  t  [ip] [sec=10] [len=4096]           TCP board->PC  (PC: iperf -s -i 1)\n"
           "  udp                                   UDP-server     (PC: iperf -c <board> -u -b 40M -i 1)\n"
           "  tcp                                   TCP-server     (PC: iperf -c <board> -i 1)\n"
           "  pipe | lib                            UDP zenden zonder / met wachten op SEND_OK\n"
           "  mbps 0 = zo snel mogelijk; q stopt een zendtest; ip mag weg na contact van de PC.\n\n");
}

/* Takes [ip] off the front of the argument list when present. */
static bool take_ip(char **args, int *argc, uint8_t ip[4])
{
    if (*argc > 0 && parse_ip(args[0], ip)) {
        if (memcmp(ip, network_config.ip, 4) == 0) {
            printf("%s is het board zelf: geef het IP-adres van de PC (ipconfig)\n", args[0]);
            return false;
        }
        remember_peer(ip);
        for (int i = 1; i < *argc; i++) args[i - 1] = args[i];
        (*argc)--;
        return true;
    }
    if (peer_known) {
        memcpy(ip, peer_ip, 4);
        return true;
    }
    printf("geef het IP-adres van de PC op\n");
    return false;
}

static void handle_command(char *line)
{
    char *args[8];
    int argc = 0;
    for (char *tok = strtok(line, " \t"); tok && argc < 8; tok = strtok(NULL, " \t")) {
        args[argc++] = tok;
    }
    if (argc == 0) {
        return;
    }
    char *cmd = args[0];
    char **a = &args[1];
    int n = argc - 1;
    uint8_t ip[4];

    if (strcmp(cmd, "u") == 0) {
        if (!take_ip(a, &n, ip)) return;
        uint32_t sec = n > 0 ? (uint32_t)atoi(a[0]) : 10u;
        float mbps = n > 1 ? strtof(a[1], NULL) : 0.0f;
        uint16_t len = n > 2 ? (uint16_t)atoi(a[2]) : 1470u;
        uint64_t interval = mbps > 0.0f ? (uint64_t)((double)len * 8000.0 / (double)mbps) : 0u;
        udp_send_test(ip, len, interval, sec ? sec : 10u);
    } else if (strcmp(cmd, "p1") == 0) {
        if (!take_ip(a, &n, ip)) return;
        uint32_t slices = n > 0 ? (uint32_t)atoi(a[0]) : 2u;
        uint32_t khz = n > 1 ? (uint32_t)atoi(a[1]) : 192u;
        uint32_t sec = n > 2 ? (uint32_t)atoi(a[2]) : 10u;
        if (slices < 1u || slices > 8u || khz == 0u) {
            printf("slices 1..8, khz > 0\n");
            return;
        }
        /* Protocol 1: 2 frames of 504 data bytes per packet; per sample time
           6 bytes IQ per slice plus 2 bytes microphone. */
        uint32_t per_packet = 2u * (504u / (6u * slices + 2u));
        double pps = (double)khz * 1000.0 / (double)per_packet;
        printf("P1: %lu slices x %lu kHz = %lu samples/pakket, %.0f pakketten/s, %.2f Mbit/s\n",
               (unsigned long)slices, (unsigned long)khz, (unsigned long)per_packet,
               pps, pps * 1032.0 * 8.0 / 1e6);
        udp_send_test(ip, 1032u, (uint64_t)(1e9 / pps), sec ? sec : 10u);
    } else if (strcmp(cmd, "t") == 0) {
        if (!take_ip(a, &n, ip)) return;
        uint32_t sec = n > 0 ? (uint32_t)atoi(a[0]) : 10u;
        uint16_t len = n > 1 ? (uint16_t)atoi(a[1]) : TCP_MAX_CHUNK;
        tcp_send_test(ip, len, sec ? sec : 10u);
    } else if (strcmp(cmd, "pipe") == 0 || strcmp(cmd, "lib") == 0) {
        send_pipelined = strcmp(cmd, "pipe") == 0;
        printf("UDP zenden: %s\n", send_pipelined ? "pipeline (zonder wachten op SEND_OK)"
                                                  : "WIZnet sendto (wacht op SEND_OK)");
        return;
    } else if (strcmp(cmd, "udp") == 0) {
        start_server(SERVER_UDP);
        return;
    } else if (strcmp(cmd, "tcp") == 0) {
        start_server(SERVER_TCP);
        return;
    } else {
        print_help();
        return;
    }
    start_server(server_mode);   /* back to listening after a send test */
}

/* A command ends with Enter, or after a short pause: some serial monitors
   send a line without any line ending. */
#define SERIAL_LINE_IDLE_US 300000u

static void poll_serial(void)
{
    static char line[96];
    static size_t len;
    static uint64_t last_char_us;
    int c;
    bool run = false;
    while ((c = getchar_timeout_us(0)) >= 0) {
        last_char_us = time_us_64();
        if (c == '\r' || c == '\n') {
            run = len > 0;
            break;
        } else if (c == 8 || c == 127) {
            if (len > 0) len--;
        } else if (isprint(c) && len < sizeof(line) - 1) {
            line[len++] = (char)c;
        }
    }
    if (!run && len > 0 && time_us_64() - last_char_us > SERIAL_LINE_IDLE_US) {
        run = true;
    }
    if (run) {
        line[len] = '\0';
        printf("> %s\n", line);
        len = 0;
        handle_command(line);
    }
}

int main(void)
{
    set_sys_clock_khz(RB_SYS_CLK_KHZ, true);
    /* set_sys_clock_khz() leaves clk_peri on pll_usb (48 MHz); run it from clk_sys. */
    clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS,
                    RB_SYS_CLK_KHZ * 1000u, RB_SYS_CLK_KHZ * 1000u);
    stdio_init_all();
    sleep_ms(2000);

    printf("\niperf_w5500: W5500-doorvoertest (iperf 2)\n");
    printf("clk_sys  = %lu Hz\n", clock_get_hz(clk_sys));
    printf("clk_peri = %lu Hz\n", clock_get_hz(clk_peri));

    if (!w5500_network_init(&network_config)) {
        panic("W5500 initialiseren mislukt");
    }
    printf("socket %u: tx=%uKB rx=%uKB\n", IPERF_SOCKET,
           (unsigned)getSn_TXBUF_SIZE(IPERF_SOCKET), (unsigned)getSn_RXBUF_SIZE(IPERF_SOCKET));
    spi_benchmark();

    print_help();
    start_server(SERVER_UDP);

    while (true) {
        poll_serial();
        w5500_network_poll();
        if (server_mode == SERVER_UDP) {
            udp_server_poll();
        } else {
            tcp_server_poll();
        }
    }
}

/**
    Copyright (c) 2022 WIZnet Co.,Ltd

    SPDX-License-Identifier: BSD-3-Clause
*/

#include <stdio.h>

#include "port_common.h"

#include "wizchip_conf.h"
#include "wizchip_spi.h"
#include "board_list.h"

#include "wizchip_qspi_pio.h"
#include "pico/stdlib.h"
#include "pico/binary_info.h"
#include "pico/critical_section.h"
#include "hardware/dma.h"
#include "hardware/spi.h"

static critical_section_t g_wizchip_cri_sec;

#ifdef USE_SPI_DMA
static uint dma_tx;
static uint dma_rx;
static dma_channel_config dma_channel_config_tx;
static dma_channel_config dma_channel_config_rx;
#endif

#ifdef USE_PIO
#if (_WIZCHIP_ == W6300)
wiznet_spi_config_t g_spi_config = {
    .clock_div_major = WIZNET_SPI_CLKDIV_MAJOR_DEFAULT,
    .clock_div_minor = WIZNET_SPI_CLKDIV_MINOR_DEFAULT,
    .clock_pin = PIO_SPI_SCK_PIN,
    .data_io0_pin = PIO_SPI_DATA_IO0_PIN,
    .data_io1_pin = PIO_SPI_DATA_IO1_PIN,
    .data_io2_pin = PIO_SPI_DATA_IO2_PIN,
    .data_io3_pin = PIO_SPI_DATA_IO3_PIN,
    .cs_pin = PIN_CS,
    .reset_pin = PIN_RST,
    .irq_pin = PIN_INT,
};
#else
wiznet_spi_config_t g_spi_config = {
    .data_in_pin = PIN_MISO,
    .data_out_pin = PIN_MOSI,
    .cs_pin = PIN_CS,
    .clock_pin = PIN_SCK,
    .irq_pin = PIN_INT,
    .reset_pin = PIN_RST,
    .clock_div_major = WIZNET_SPI_CLKDIV_MAJOR_DEFAULT,
    .clock_div_minor = WIZNET_SPI_CLKDIV_MINOR_DEFAULT,
};
#endif
#endif

wiznet_spi_handle_t spi_handle;

static inline void wizchip_select(void)
{
    gpio_put(PIN_CS, 0);
}

static inline void wizchip_deselect(void)
{
    gpio_put(PIN_CS, 1);
}

void wizchip_reset()
{
    gpio_init(PIN_RST);

#if defined(USE_PIO) && (_WIZCHIP_ == W5500)
    gpio_pull_up(PIN_RST);
    gpio_set_dir(PIN_RST, GPIO_OUT);
    sleep_ms(5);
#else
    gpio_set_dir(PIN_RST, GPIO_OUT);
#endif

    gpio_put(PIN_RST, 0);
    sleep_ms(100);

    gpio_put(PIN_RST, 1);
    sleep_ms(100);

#if (PIN_RST <= 31)
    bi_decl(bi_1pin_with_name(PIN_RST, "WIZCHIP RESET"));
#endif
}

#ifndef USE_PIO

static uint8_t wizchip_read(void)
{
    uint8_t rx_data = 0;
    uint8_t tx_data = 0xFF;

    spi_read_blocking(SPI_PORT, tx_data, &rx_data, 1);

    return rx_data;
}

static void wizchip_write(uint8_t tx_data)
{
    spi_write_blocking(SPI_PORT, &tx_data, 1);
}

/*
    Belangrijk voor snelheid:
    deze burst functies sturen meerdere bytes in één SPI-call.
    Zonder deze callback gebruikt de WIZnet-library vaak byte-per-byte SPI.
*/
#ifndef USE_SPI_DMA
static void wizchip_read_burst(uint8_t *pBuf, uint16_t len)
{
    spi_read_blocking(SPI_PORT, 0xFF, pBuf, len);
}

static void wizchip_write_burst(uint8_t *pBuf, uint16_t len)
{
    spi_write_blocking(SPI_PORT, pBuf, len);
}
#endif

#if (_WIZCHIP_ == W6100)
static void wizchip_read_buf(uint8_t *rx_data, datasize_t len)
{
    spi_read_blocking(SPI_PORT, 0xFF, rx_data, len);
}

static void wizchip_write_buf(uint8_t *tx_data, datasize_t len)
{
    spi_write_blocking(SPI_PORT, tx_data, len);
}
#endif

#ifdef USE_SPI_DMA

static void wizchip_read_burst(uint8_t *pBuf, uint16_t len)
{
    uint8_t dummy_data = 0xFF;

    channel_config_set_read_increment(&dma_channel_config_tx, false);
    channel_config_set_write_increment(&dma_channel_config_tx, false);

    dma_channel_configure(
        dma_tx,
        &dma_channel_config_tx,
        &spi_get_hw(SPI_PORT)->dr,
        &dummy_data,
        len,
        false
    );

    channel_config_set_read_increment(&dma_channel_config_rx, false);
    channel_config_set_write_increment(&dma_channel_config_rx, true);

    dma_channel_configure(
        dma_rx,
        &dma_channel_config_rx,
        pBuf,
        &spi_get_hw(SPI_PORT)->dr,
        len,
        false
    );

    dma_start_channel_mask((1u << dma_tx) | (1u << dma_rx));
    dma_channel_wait_for_finish_blocking(dma_rx);
}

static void wizchip_write_burst(uint8_t *pBuf, uint16_t len)
{
    uint8_t dummy_data = 0xFF;

    channel_config_set_read_increment(&dma_channel_config_tx, true);
    channel_config_set_write_increment(&dma_channel_config_tx, false);

    dma_channel_configure(
        dma_tx,
        &dma_channel_config_tx,
        &spi_get_hw(SPI_PORT)->dr,
        pBuf,
        len,
        false
    );

    channel_config_set_read_increment(&dma_channel_config_rx, false);
    channel_config_set_write_increment(&dma_channel_config_rx, false);

    dma_channel_configure(
        dma_rx,
        &dma_channel_config_rx,
        &dummy_data,
        &spi_get_hw(SPI_PORT)->dr,
        len,
        false
    );

    dma_start_channel_mask((1u << dma_tx) | (1u << dma_rx));
    dma_channel_wait_for_finish_blocking(dma_rx);
}

#endif
#endif

static void wizchip_critical_section_lock(void)
{
    critical_section_enter_blocking(&g_wizchip_cri_sec);
}

static void wizchip_critical_section_unlock(void)
{
    critical_section_exit(&g_wizchip_cri_sec);
}

void wizchip_spi_initialize(void)
{
#ifdef USE_PIO

    spi_handle = wiznet_spi_pio_open(&g_spi_config);
    (*spi_handle)->set_active(spi_handle);

#else

    uint actual_spi = spi_init(SPI_PORT, SPI_CLK * 1000 * 1000);

    printf("SPI requested: %d MHz\r\n", SPI_CLK);
    printf("SPI actual: %u Hz\r\n", actual_spi);

    /* SPI mode 3 (CPOL=1, CPHA=1); the W5500 supports modes 0 and 3. In
       mode 0 the PL022 inserts an idle gap after every byte, so a burst
       reaches only ~83 % of the SPI clock; in mode 3 bytes run back to back.
       -DWIZ_SPI_MODE3=0 restores mode 0. */
#ifndef WIZ_SPI_MODE3
#define WIZ_SPI_MODE3 1
#endif
#if WIZ_SPI_MODE3
    spi_set_format(SPI_PORT, 8, SPI_CPOL_1, SPI_CPHA_1, SPI_MSB_FIRST);
    printf("SPI mode: 3\r\n");
#else
    printf("SPI mode: 0\r\n");
#endif

    gpio_set_function(PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(PIN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(PIN_MISO, GPIO_FUNC_SPI);

    /* Pad tuning for SCK/MOSI (driven by the RP2350). MISO is driven by the
       W5500, so its pad drive settings have no effect.
       Override at build time, e.g.:
         -DWIZ_SPI_PAD_TUNE=0                      (SDK defaults: 4 mA, slow)
         -DWIZ_SPI_DRIVE=GPIO_DRIVE_STRENGTH_12MA
         -DWIZ_SPI_SLEW=GPIO_SLEW_RATE_SLOW
       Without series resistors, check SCK/MOSI with a scope for overshoot. */
#ifndef WIZ_SPI_PAD_TUNE
#define WIZ_SPI_PAD_TUNE 1
#endif
#ifndef WIZ_SPI_DRIVE
#define WIZ_SPI_DRIVE GPIO_DRIVE_STRENGTH_8MA
#endif
#ifndef WIZ_SPI_SLEW
#define WIZ_SPI_SLEW GPIO_SLEW_RATE_FAST
#endif
/* MISO input Schmitt trigger (hysteresis), on by default as in the SDK.
   Turning it off saves a little input delay, but did not make 50 MHz work. */
#ifndef WIZ_SPI_MISO_SCHMITT
#define WIZ_SPI_MISO_SCHMITT 1
#endif
#if WIZ_SPI_PAD_TUNE
    gpio_set_drive_strength(PIN_SCK,  WIZ_SPI_DRIVE);
    gpio_set_drive_strength(PIN_MOSI, WIZ_SPI_DRIVE);
    gpio_set_slew_rate(PIN_SCK,  WIZ_SPI_SLEW);
    gpio_set_slew_rate(PIN_MOSI, WIZ_SPI_SLEW);
    gpio_set_input_hysteresis_enabled(PIN_MISO, WIZ_SPI_MISO_SCHMITT);
    printf("SPI pads: drive=%d (0=2mA,1=4mA,2=8mA,3=12mA) slew=%s miso_schmitt=%s\r\n",
           (int)gpio_get_drive_strength(PIN_SCK),
           gpio_get_slew_rate(PIN_SCK) == GPIO_SLEW_RATE_FAST ? "fast" : "slow",
           gpio_is_input_hysteresis_enabled(PIN_MISO) ? "on" : "off");
#endif

#if (PIN_MISO <= 31) && (PIN_MOSI <= 31) && (PIN_SCK <= 31)
    bi_decl(bi_3pins_with_func(PIN_MISO, PIN_MOSI, PIN_SCK, GPIO_FUNC_SPI));
#endif

    gpio_init(PIN_CS);
    gpio_set_dir(PIN_CS, GPIO_OUT);
    gpio_put(PIN_CS, 1);

#if (PIN_CS <= 31)
    bi_decl(bi_1pin_with_name(PIN_CS, "W5x00 CHIP SELECT"));
#endif

#ifdef USE_SPI_DMA

    dma_tx = dma_claim_unused_channel(true);
    dma_rx = dma_claim_unused_channel(true);

    dma_channel_config_tx = dma_channel_get_default_config(dma_tx);
    channel_config_set_transfer_data_size(&dma_channel_config_tx, DMA_SIZE_8);

    dma_channel_config_rx = dma_channel_get_default_config(dma_rx);
    channel_config_set_transfer_data_size(&dma_channel_config_rx, DMA_SIZE_8);

// #if SPI_PORT == spi0
//     channel_config_set_dreq(&dma_channel_config_tx, DREQ_SPI0_TX);
//     channel_config_set_dreq(&dma_channel_config_rx, DREQ_SPI0_RX);
// #else
//     channel_config_set_dreq(&dma_channel_config_tx, DREQ_SPI1_TX);
//     channel_config_set_dreq(&dma_channel_config_rx, DREQ_SPI1_RX);
// #endif

channel_config_set_dreq(&dma_channel_config_tx, spi_get_dreq(SPI_PORT, true));
channel_config_set_dreq(&dma_channel_config_rx, spi_get_dreq(SPI_PORT, false));

    channel_config_set_read_increment(&dma_channel_config_rx, false);
    channel_config_set_write_increment(&dma_channel_config_rx, true);

#endif
#endif
}

void wizchip_cris_initialize(void)
{
    critical_section_init(&g_wizchip_cri_sec);
    reg_wizchip_cris_cbfunc(wizchip_critical_section_lock, wizchip_critical_section_unlock);
}

void wizchip_initialize(void)
{
#ifdef USE_PIO

    (*spi_handle)->frame_end();

#if (_WIZCHIP_ == W6300)
    reg_wizchip_qspi_cbfunc((*spi_handle)->read_byte, (*spi_handle)->write_byte);
#else
    reg_wizchip_spi_cbfunc((*spi_handle)->read_byte, (*spi_handle)->write_byte);
    reg_wizchip_spiburst_cbfunc((*spi_handle)->read_buffer, (*spi_handle)->write_buffer);
#endif

    reg_wizchip_cs_cbfunc((*spi_handle)->frame_start, (*spi_handle)->frame_end);

#else

    wizchip_deselect();

    reg_wizchip_cs_cbfunc(wizchip_select, wizchip_deselect);

#if (_WIZCHIP_ == W6100)

    reg_wizchip_spi_cbfunc(
        wizchip_read,
        wizchip_write,
        wizchip_read_buf,
        wizchip_write_buf
    );

#else

    reg_wizchip_spi_cbfunc(wizchip_read, wizchip_write);

    /*
        Deze regel is de belangrijke fix voor W5500 throughput.
        Werkt met normale SPI én met DMA, afhankelijk van USE_SPI_DMA.
    */
    reg_wizchip_spiburst_cbfunc(wizchip_read_burst, wizchip_write_burst);

#endif
#endif

    uint8_t temp;

#if (_WIZCHIP_ == W5100S)
    uint8_t memsize[2][4] = {
        {2, 2, 2, 2},
        {2, 2, 2, 2}
    };
#elif (_WIZCHIP_ == W5500)
    /*
        TX/RX bufferverdeling.
        Socket 0 verwerkt de HPSDR-stream; socket 1 wordt gebruikt voor DHCP.
        W5500-socketbuffers ondersteunen alleen machten van twee en mogen samen
        maximaal 16 KB per richting gebruiken.

        Socket 0:
        TX = 8 KB
        RX = 8 KB

        Socket 1:
        TX = 2 KB
        RX = 2 KB

        Overige sockets:
        0 KB
    */
#ifdef RADIOBERRY_WEBSDR_NETWORK
    /* HTTP sockets 0, 2, 3; DHCP socket 1. 14 KB per direction. */
    uint8_t memsize[2][8] = {
        {4, 2, 4, 4, 0, 0, 0, 0},
        {4, 2, 4, 4, 0, 0, 0, 0}
    };
#else
    uint8_t memsize[2][8] = {
        {8, 2, 0, 0, 0, 0, 0, 0},
        {8, 2, 0, 0, 0, 0, 0, 0}
    };
#endif
#elif (_WIZCHIP_ == W6100)
    uint8_t memsize[2][8] = {
        {2, 2, 2, 2, 2, 2, 2, 2},
        {2, 2, 2, 2, 2, 2, 2, 2}
    };
#elif (_WIZCHIP_ == W6300)
    uint8_t memsize[2][8] = {
        {4, 4, 4, 4, 4, 4, 4, 4},
        {4, 4, 4, 4, 4, 4, 4, 4}
    };
#endif

    if (ctlwizchip(CW_INIT_WIZCHIP, (void *)memsize) == -1) {
#if _WIZCHIP_ <= W5500
        printf("W5x00 initialized fail\r\n");
#else
        printf("W6x00 initialized fail\r\n");
#endif
        return;
    }

#ifndef RADIOBERRY_WEBSDR_NETWORK
    do {
        if (ctlwizchip(CW_GET_PHYLINK, (void *)&temp) == -1) {
            printf("Unknown PHY link status\r\n");
            return;
        }
    } while (temp == PHY_LINK_OFF);
#else
    /* DHCP has a bounded startup wait, even with an unplugged cable. */
    (void)temp;
#endif
}

void wizchip_check(void)
{
#if (_WIZCHIP_ == W5100S)

    if (getVER() != 0x51) {
        printf("ACCESS ERR : VERSION != 0x51, read value = 0x%02x\r\n", getVER());
        while (1) {
        }
    }

#elif (_WIZCHIP_ == W5500)

    if (getVERSIONR() != 0x04) {
        printf("ACCESS ERR : VERSION != 0x04, read value = 0x%02x\r\n", getVERSIONR());
        while (1) {
        }
    }

#elif (_WIZCHIP_ == W6100)

    if (getCIDR() != 0x6100) {
        printf("ACCESS ERR : VERSION != 0x6100, read value = 0x%02x\r\n", getCIDR());
        while (1) {
        }
    }

#elif (_WIZCHIP_ == W6300)

    if (getCIDR() != 0x6300) {
        printf("ACCESS ERR : VERSION != 0x6300, read value = 0x%02x\r\n", getCIDR());
        while (1) {
        }
    }

#endif
}

void network_initialize(wiz_NetInfo net_info)
{
#if _WIZCHIP_ <= W5500
    ctlnetwork(CN_SET_NETINFO, (void *)&net_info);
#else
    uint8_t syslock = SYS_NET_LOCK;
    ctlwizchip(CW_SYS_UNLOCK, &syslock);
    ctlnetwork(CN_SET_NETINFO, (void *)&net_info);
#endif
}

void print_network_information(wiz_NetInfo net_info)
{
    uint8_t tmp_str[8] = {0};

    ctlnetwork(CN_GET_NETINFO, (void *)&net_info);
    ctlwizchip(CW_GET_ID, (void *)tmp_str);

#if _WIZCHIP_ <= W5500

    if (net_info.dhcp == NETINFO_DHCP) {
        printf("====================================================================================================\r\n");
        printf("%s network configuration : DHCP\r\n\r\n", (char *)tmp_str);
    } else {
        printf("====================================================================================================\r\n");
        printf("%s network configuration : static\r\n\r\n", (char *)tmp_str);
    }

    printf("MAC         : %02X:%02X:%02X:%02X:%02X:%02X\r\n",
           net_info.mac[0],
           net_info.mac[1],
           net_info.mac[2],
           net_info.mac[3],
           net_info.mac[4],
           net_info.mac[5]);

    printf("IP          : %d.%d.%d.%d\r\n",
           net_info.ip[0],
           net_info.ip[1],
           net_info.ip[2],
           net_info.ip[3]);

    printf("Subnet Mask : %d.%d.%d.%d\r\n",
           net_info.sn[0],
           net_info.sn[1],
           net_info.sn[2],
           net_info.sn[3]);

    printf("Gateway     : %d.%d.%d.%d\r\n",
           net_info.gw[0],
           net_info.gw[1],
           net_info.gw[2],
           net_info.gw[3]);

    printf("DNS         : %d.%d.%d.%d\r\n",
           net_info.dns[0],
           net_info.dns[1],
           net_info.dns[2],
           net_info.dns[3]);

    printf("====================================================================================================\r\n\r\n");

#else

    printf("==========================================================\r\n");
    printf("%s network configuration\r\n\r\n", (char *)tmp_str);

    printf("MAC         : %02X:%02X:%02X:%02X:%02X:%02X\r\n",
           net_info.mac[0],
           net_info.mac[1],
           net_info.mac[2],
           net_info.mac[3],
           net_info.mac[4],
           net_info.mac[5]);

    printf("IP          : %d.%d.%d.%d\r\n",
           net_info.ip[0],
           net_info.ip[1],
           net_info.ip[2],
           net_info.ip[3]);

    printf("Subnet Mask : %d.%d.%d.%d\r\n",
           net_info.sn[0],
           net_info.sn[1],
           net_info.sn[2],
           net_info.sn[3]);

    printf("Gateway     : %d.%d.%d.%d\r\n",
           net_info.gw[0],
           net_info.gw[1],
           net_info.gw[2],
           net_info.gw[3]);

    printf("DNS         : %d.%d.%d.%d\r\n",
           net_info.dns[0],
           net_info.dns[1],
           net_info.dns[2],
           net_info.dns[3]);

    print_ipv6_addr("GW6 ", net_info.gw6);
    print_ipv6_addr("LLA ", net_info.lla);
    print_ipv6_addr("GUA ", net_info.gua);
    print_ipv6_addr("SUB6", net_info.sn6);
    print_ipv6_addr("DNS6", net_info.dns6);

    printf("==========================================================\r\n\r\n");

#endif
}

void print_ipv6_addr(uint8_t *name, uint8_t *ip6addr)
{
    printf("%s        : ", name);

    printf("%04X:%04X",
           ((uint16_t)ip6addr[0] << 8) | ((uint16_t)ip6addr[1]),
           ((uint16_t)ip6addr[2] << 8) | ((uint16_t)ip6addr[3]));

    printf(":%04X:%04X",
           ((uint16_t)ip6addr[4] << 8) | ((uint16_t)ip6addr[5]),
           ((uint16_t)ip6addr[6] << 8) | ((uint16_t)ip6addr[7]));

    printf(":%04X:%04X",
           ((uint16_t)ip6addr[8] << 8) | ((uint16_t)ip6addr[9]),
           ((uint16_t)ip6addr[10] << 8) | ((uint16_t)ip6addr[11]));

    printf(":%04X:%04X\r\n",
           ((uint16_t)ip6addr[12] << 8) | ((uint16_t)ip6addr[13]),
           ((uint16_t)ip6addr[14] << 8) | ((uint16_t)ip6addr[15]));
}

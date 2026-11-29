/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          FujiNet ISA card: the option ROM window and the two ports of
 *          the card's bus controller, with the FujiNet side reached over
 *          Bus-over-IP (BoIP) the way the serial FujiNet device is.
 *          Plugs into the PC ISA bus and the PCjr side bus.
 *
 * Authors: FujiNet Project
 *
 *          Copyright 2026 FujiNet Project.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/io.h>
#include <86box/timer.h>
#include <86box/mem.h>
#include <86box/machine.h>
#include <86box/char.h>
#include <86box/log.h>
#include <86box/plat.h>
#include <86box/plat_netsocket.h>
#include <86box/rom.h>

#define FUJINET_ISA_DEFAULT_HOST "127.0.0.1"
#define FUJINET_ISA_DEFAULT_PORT 1987

#define FUJINET_ISA_ROM_MAX      0x4000
#define FUJINET_ISA_POLL_US      100000.0
#define FUJINET_ISA_VERSION      1

/* STATUS bits; CONTROL commands. */
#define ST_AVAIL                 0x80
#define ST_PCJR                  0x08
#define ST_BOOT                  0x04
#define ST_LINK                  0x02
#define ST_TXRDY                 0x01
#define CTL_BOOT_SET             0x10
#define CTL_BOOT_CLEAR           0x20
#define CTL_DROP_RX              0x40

/* The ROM's patch table, which the card fills in at power-on. */
#define PATCH_OFFSET             0x10
#define PATCH_MAGIC              "FNISA"
#define PATCH_IO_BASE            (PATCH_OFFSET + 5)
#define PATCH_FLAGS              (PATCH_OFFSET + 7)
#define PATCH_VERSION            (PATCH_OFFSET + 8)
#define PATCH_FLAG_PCJR          0x01
#define PATCH_FLAG_FD4           0x02

/* From D0000h up a PCjr checks the cartridge CRC instead of the sum. */
#define PCJR_CRC_BASE            0xd0000

#ifdef ENABLE_FUJINET_ISA_LOG
int fujinet_isa_do_log = ENABLE_FUJINET_ISA_LOG;

static void
fujinet_isa_log(void *priv, const char *fmt, ...)
{
    va_list ap;

    if (fujinet_isa_do_log) {
        va_start(ap, fmt);
        log_out(priv, fmt, ap);
        va_end(ap);
    }
}
#else
#    define fujinet_isa_log(priv, fmt, ...)
#endif

enum {
    LINK_DISCONNECTED = 0,
    LINK_CONNECTING,
    LINK_CONNECTED
};

typedef struct fujinet_isa_t {
    void *log;

    SOCKET   sock;
    int      state;
    uint32_t next_attempt;
    char     host[256];
    int      port_num;

    uint16_t io_base;
    uint32_t rom_addr;
    uint32_t rom_size;
    int      pcjr;
    uint8_t  boot;

    uint8_t       rom[FUJINET_ISA_ROM_MAX];
    mem_mapping_t rom_mapping;

    pc_timer_t poll_timer;

    uint8_t  rx_buf[2048];
    uint16_t rx_pos;
    uint16_t rx_len;
    uint8_t  tx_buf[4096];
    uint16_t tx_len;
} fujinet_isa_t;

static char_fujinet_trace_t fujinet_isa_trace;
static int                  fujinet_isa_links;

/* Byte tap for an embedding host's debugger: dir 0 = to the guest, 1 = from it. */
void
fujinet_isa_set_trace(char_fujinet_trace_t cb)
{
    fujinet_isa_trace = cb;
}

/* How many cards have their link up, for an embedding host's status. */
int
fujinet_isa_connected(void)
{
    return fujinet_isa_links;
}

static void
fujinet_isa_disconnect(fujinet_isa_t *dev)
{
    if (dev->state == LINK_CONNECTED)
        fujinet_isa_links--;
    if (CHAR_FD_VALID(dev->sock)) {
        plat_netsocket_close(dev->sock);
        dev->sock = (SOCKET) -1;
    }
    dev->state  = LINK_DISCONNECTED;
    dev->rx_pos = dev->rx_len = 0;
    dev->tx_len = 0;
}

/* Throttled to one attempt per CHAR_RECONNECT_MS, so it is safe to call on
 * every port access. */
static void
fujinet_isa_poll_connect(fujinet_isa_t *dev)
{
    uint32_t now = plat_get_ticks();

    switch (dev->state) {
        case LINK_DISCONNECTED:
            if ((dev->next_attempt != 0) && ((now - dev->next_attempt) < CHAR_RECONNECT_MS))
                break;
            dev->next_attempt = now;
            dev->sock         = plat_netsocket_create(NET_SOCKET_TCP);
            if (!CHAR_FD_VALID(dev->sock))
                break;
            if (plat_netsocket_connect(dev->sock, dev->host, (unsigned short) dev->port_num) == 0)
                dev->state = LINK_CONNECTING;
            else {
                plat_netsocket_close(dev->sock);
                dev->sock = (SOCKET) -1;
            }
            break;

        case LINK_CONNECTING:
            switch (plat_netsocket_connected(dev->sock)) {
                case 1:
                    dev->state = LINK_CONNECTED;
                    fujinet_isa_links++;
                    fujinet_isa_log(dev->log, "Connected to %s:%d\n", dev->host, dev->port_num);
                    break;
                case -1:
                    fujinet_isa_disconnect(dev);
                    dev->next_attempt = now;
                    break;
                default:
                    break;
            }
            break;

        default:
            break;
    }
}

static void
fujinet_isa_flush_tx(fujinet_isa_t *dev)
{
    int wouldblock = 0;
    int sent;

    if ((dev->state != LINK_CONNECTED) || (dev->tx_len == 0))
        return;

    sent = plat_netsocket_send(dev->sock, dev->tx_buf, dev->tx_len, &wouldblock);
    if (sent < 0) {
        if (!wouldblock)
            fujinet_isa_disconnect(dev);
        return;
    }
    if (fujinet_isa_trace && (sent > 0))
        fujinet_isa_trace(1, dev->tx_buf, (size_t) sent);
    memmove(dev->tx_buf, dev->tx_buf + sent, dev->tx_len - sent);
    dev->tx_len -= (uint16_t) sent;
}

static void
fujinet_isa_fill_rx(fujinet_isa_t *dev)
{
    int wouldblock = 0;
    int got;

    if ((dev->state != LINK_CONNECTED) || (dev->rx_pos < dev->rx_len))
        return;

    got = plat_netsocket_receive(dev->sock, dev->rx_buf, sizeof(dev->rx_buf), &wouldblock);
    if (got > 0) {
        dev->rx_pos = 0;
        dev->rx_len = (uint16_t) got;
    } else if ((got == 0) || !wouldblock)
        fujinet_isa_disconnect(dev);
}

static void
fujinet_isa_service(fujinet_isa_t *dev)
{
    fujinet_isa_poll_connect(dev);
    fujinet_isa_flush_tx(dev);
    fujinet_isa_fill_rx(dev);
}

/* The card keeps its link to FujiNet up on its own, as the real one's USB
 * link is, whether or not the PC is using it. */
static void
fujinet_isa_poll(void *priv)
{
    fujinet_isa_t *dev = (fujinet_isa_t *) priv;

    fujinet_isa_poll_connect(dev);
    fujinet_isa_flush_tx(dev);
    timer_on_auto(&dev->poll_timer, FUJINET_ISA_POLL_US);
}

static uint8_t
fujinet_isa_status(fujinet_isa_t *dev)
{
    uint8_t status = 0;

    fujinet_isa_service(dev);
    if (dev->rx_pos < dev->rx_len)
        status |= ST_AVAIL;
    if (dev->pcjr)
        status |= ST_PCJR;
    if (dev->boot)
        status |= ST_BOOT;
    if (dev->state == LINK_CONNECTED) {
        status |= ST_LINK;
        if (dev->tx_len < sizeof(dev->tx_buf))
            status |= ST_TXRDY;
    }

    return status;
}

static uint8_t
fujinet_isa_in(uint16_t port, void *priv)
{
    fujinet_isa_t *dev = (fujinet_isa_t *) priv;

    if ((port - dev->io_base) == 1)
        return fujinet_isa_status(dev);

    fujinet_isa_service(dev);
    if (dev->rx_pos < dev->rx_len) {
        if (fujinet_isa_trace)
            fujinet_isa_trace(0, dev->rx_buf + dev->rx_pos, 1);
        return dev->rx_buf[dev->rx_pos++];
    }

    return 0x00;
}

static void
fujinet_isa_out(uint16_t port, uint8_t val, void *priv)
{
    fujinet_isa_t *dev = (fujinet_isa_t *) priv;

    if ((port - dev->io_base) == 0) {
        if ((dev->state == LINK_CONNECTED) && (dev->tx_len < sizeof(dev->tx_buf)))
            dev->tx_buf[dev->tx_len++] = val;
        fujinet_isa_service(dev);
        return;
    }

    switch (val) {
        case CTL_BOOT_SET:
            dev->boot = 1;
            break;
        case CTL_BOOT_CLEAR:
            dev->boot = 0;
            break;
        case CTL_DROP_RX:
            dev->rx_pos = dev->rx_len = 0;
            break;
        default:
            break;
    }
}

static uint8_t
fujinet_isa_rom_read(uint32_t addr, void *priv)
{
    const fujinet_isa_t *dev = (fujinet_isa_t *) priv;

    return dev->rom[(addr - dev->rom_addr) & (dev->rom_size - 1)];
}

/* x^16 + x^12 + x^5 + 1 from FFFFh, over the whole module: the PCjr BIOS
 * wants 0. */
static uint16_t
fujinet_isa_pcjr_crc(const uint8_t *data, uint32_t len)
{
    uint16_t crc = 0xffff;

    for (uint32_t idx = 0; idx < len; idx++) {
        crc ^= (uint16_t) (data[idx] << 8);
        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 0x8000) ? (uint16_t) ((crc << 1) ^ 0x1021) : (uint16_t) (crc << 1);
    }

    return crc;
}

/* What the card does at power-on: tell the ROM where its ports are, then
 * make the image pass the BIOS's check again. */
static void
fujinet_isa_patch_rom(fujinet_isa_t *dev, int fd4)
{
    uint8_t  sum = 0;
    uint16_t crc;

    if (memcmp(dev->rom + PATCH_OFFSET, PATCH_MAGIC, strlen(PATCH_MAGIC)) != 0) {
        fujinet_isa_log(dev->log, "ROM has no patch table\n");
        return;
    }

    dev->rom[PATCH_IO_BASE]     = dev->io_base & 0xff;
    dev->rom[PATCH_IO_BASE + 1] = dev->io_base >> 8;
    dev->rom[PATCH_FLAGS]       = (dev->pcjr ? PATCH_FLAG_PCJR : 0) | (fd4 ? PATCH_FLAG_FD4 : 0);
    dev->rom[PATCH_VERSION]     = FUJINET_ISA_VERSION;

    if (dev->pcjr && (dev->rom_addr >= PCJR_CRC_BASE)) {
        crc                         = fujinet_isa_pcjr_crc(dev->rom, dev->rom_size - 2);
        dev->rom[dev->rom_size - 2] = crc >> 8;
        dev->rom[dev->rom_size - 1] = crc & 0xff;
        return;
    }

    for (uint32_t idx = 0; idx < (dev->rom_size - 1); idx++)
        sum += dev->rom[idx];
    dev->rom[dev->rom_size - 1] = (uint8_t) -sum;
}

static int
fujinet_isa_load_rom(fujinet_isa_t *dev, const char *fn)
{
    FILE  *fp = plat_fopen(fn, "rb");
    size_t got;

    if (fp == NULL)
        fp = rom_fopen(fn, "rb");
    if (fp == NULL)
        return 0;

    got = fread(dev->rom, 1, sizeof(dev->rom), fp);
    fclose(fp);

    /* A power of two, so the window can be masked. */
    dev->rom_size = 0x800;
    while (dev->rom_size < got)
        dev->rom_size <<= 1;

    return got > 0;
}

static void
fujinet_isa_reset(void *priv)
{
    fujinet_isa_t *dev = (fujinet_isa_t *) priv;

    /* RESET DRV clears BOOT; a guest warm reboot does not reach here. */
    dev->boot = 0;
}

static void
fujinet_isa_close(void *priv)
{
    fujinet_isa_t *dev = (fujinet_isa_t *) priv;

    timer_disable(&dev->poll_timer);
    fujinet_isa_disconnect(dev);
    if (dev->log != NULL)
        log_close(dev->log);
    free(dev);
}

static void *
fujinet_isa_init(const device_t *info)
{
    fujinet_isa_t *dev = (fujinet_isa_t *) calloc(1, sizeof(fujinet_isa_t));

    dev->sock     = (SOCKET) -1;
    dev->state    = LINK_DISCONNECTED;
    dev->log      = log_open("FujiNet ISA");
    dev->io_base  = device_get_config_hex16("base");
    dev->rom_addr = device_get_config_hex20("bios_addr");
    dev->pcjr     = machine_has_bus(machine, MACHINE_BUS_SIDECAR);
    strncpy(dev->host, device_get_config_string("host"), sizeof(dev->host) - 1);
    dev->port_num = device_get_config_int("port");

    if (fujinet_isa_load_rom(dev, device_get_config_string("rom_file"))) {
        fujinet_isa_patch_rom(dev, device_get_config_int("fd4"));
        mem_mapping_add(&dev->rom_mapping, dev->rom_addr, dev->rom_size,
                        fujinet_isa_rom_read, NULL, NULL,
                        NULL, NULL, NULL,
                        dev->rom, MEM_MAPPING_EXTERNAL | MEM_MAPPING_ROM_WS, dev);
    } else
        fujinet_isa_log(dev->log, "No ROM image\n");

    io_sethandler(dev->io_base, 2,
                  fujinet_isa_in, NULL, NULL,
                  fujinet_isa_out, NULL, NULL,
                  dev);

    timer_add(&dev->poll_timer, fujinet_isa_poll, dev, 0);
    timer_on_auto(&dev->poll_timer, FUJINET_ISA_POLL_US);

    (void) info;
    return dev;
}

// clang-format off
static const device_config_t fujinet_isa_config[] = {
    {
        .name           = "base",
        .description    = "I/O Address",
        .type           = CONFIG_HEX16,
        .default_string = NULL,
        .default_int    = 0x2c0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "2C0H", .value = 0x2c0 },
            { .description = "2A0H", .value = 0x2a0 },
            { .description = "280H", .value = 0x280 },
            { .description = "300H", .value = 0x300 },
            { .description = ""                     }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "bios_addr",
        .description    = "ROM Address",
        .type           = CONFIG_HEX20,
        .default_string = NULL,
        .default_int    = 0xcc000,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "CC000H", .value = 0xcc000 },
            { .description = "C8000H", .value = 0xc8000 },
            { .description = "D0000H", .value = 0xd0000 },
            { .description = "D8000H", .value = 0xd8000 },
            { .description = ""                         }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "fd4",
        .description    = "Allow 4 floppy units with a hard disk",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "rom_file",
        .description    = "ROM image",
        .type           = CONFIG_FNAME,
        .default_string = "roms/network/fujinet/fujiisa.rom",
        .default_int    = 0,
        .file_filter    = "ROM images (*.rom *.bin)|*.rom,*.bin",
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "host",
        .description    = "FujiNet host",
        .type           = CONFIG_STRING,
        .default_string = FUJINET_ISA_DEFAULT_HOST,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "port",
        .description    = "FujiNet BoIP port",
        .type           = CONFIG_SPINNER,
        .default_string = NULL,
        .default_int    = FUJINET_ISA_DEFAULT_PORT,
        .file_filter    = NULL,
        .spinner        = { .min = 1, .max = 32767, .step = 1 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};
// clang-format on

const device_t fujinet_isa_device = {
    .name          = "FujiNet ISA",
    .internal_name = "fujinet_isa",
    .flags         = DEVICE_ISA | DEVICE_SIDECAR,
    .local         = 0,
    .init          = fujinet_isa_init,
    .close         = fujinet_isa_close,
    .reset         = fujinet_isa_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = fujinet_isa_config
};

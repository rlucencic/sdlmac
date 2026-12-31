/*
 * Macintosh Plus / SE / Classic emulator with SDL 3.
 *
 * The Pi's side (window, sound, keyboard, setup screen, web page, console,
 * settings, the data folder) is the shared runtime in ../sdlemu, the
 * machine esp32mac's; this file plugs the Mac into it, as esp32mac's
 * main/main.c does on the boards (and mostly is that file): memory,
 * ROM, settings, keyboard map, touch, disks, status.
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <unistd.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif
#include "emu/log.h"
#include "emu/console.h"
#include "emu/emu.h"
#include "emu/net.h"
#include "macfiles_js.h"
#include "mac.h"
#include "rom_store.h"
#include "settings.h"

static const char *TAG = "main";

static mac_config_t s_cfg;
static uint8_t s_pram[MAC_PRAM_SIZE];
static volatile bool s_pram_dirty;
static const char *s_rom_name;

static const char *const model_names[] = { "Mac Plus", "Mac SE", "Classic", "" };
static const char *const model_full[] = { "Macintosh Plus", "Macintosh SE", "Macintosh Classic" };
static const char *const rom_files[] = { "plus", "se", "classic" };

/* ---- Memory: Mac RAM (up to 4 MB) and the ROM copy ---- */

static uint16_t s_ram_limit_kb = 4096;

static uint32_t ram_wanted(void)
{
    uint16_t kb = settings.ram_kb < s_ram_limit_kb ? settings.ram_kb : s_ram_limit_kb;
    return kb * 1024u;
}

static void reserve_memory(void)
{
    settings_load();
    if (!settings_load_pram(s_pram)) {
        mac_pram_defaults(s_pram, settings.model);
    }
    /* No copies of the CPU core's opcode tables (the boards' copies are in
     * faster memory than flash; and MAC_OPCODE_TABLES_SIZE counts 4-byte
     * pointers, the Pi's are 8): Musashi's own
     */
    s_cfg.opcode_tables = NULL;
    uint32_t ram_size = ram_wanted();
    if (ram_size / 1024 != settings.ram_kb) {
        EMU_LOGW(TAG, "no room for %u KB of Mac RAM, using %u KB", (unsigned)settings.ram_kb,
                 (unsigned)(ram_size / 1024));
    }
    s_cfg.ram = malloc(ram_size);
    s_cfg.ram_size = ram_size;
    s_cfg.rom_copy = malloc(ROM_MAX_SIZE);
}

/* ---- Parameter RAM: saved from the stats thread, not the emulation, and at the end ---- */

static void pram_changed(void)
{
    s_pram_dirty = true;
}

static void every_second(void)
{
    if (s_pram_dirty) {
        s_pram_dirty = false;
        settings_save_pram(s_pram);
    }
    if (mac_scsi_dirty()) {
        mac_scsi_flush();
    }
}

/* ---- LocalTalk (LLAP over UDP, default 127.0.0.1:2336; MAC_LT_PORT / MAC_LT_PEER) ---- */
#ifndef _WIN32
static int s_lt_fd = -1;
static struct sockaddr_in s_lt_peer;
static bool s_lt_opened;

static void lt_open(void)
{
    if (s_lt_opened) {
        return;
    }
    s_lt_opened = true;
    int port = 2336, peer_port = 2336;
    const char *env_port = getenv("MAC_LT_PORT");
    if (env_port && atoi(env_port) > 0) {
        port = atoi(env_port);
    }
    char peer_host[64] = "127.0.0.1";
    const char *env_peer = getenv("MAC_LT_PEER");
    if (env_peer && *env_peer) {
        const char *colon = strchr(env_peer, ':');
        if (colon) {
            size_t len = (size_t)(colon - env_peer);
            if (len < sizeof(peer_host)) {
                memcpy(peer_host, env_peer, len);
                peer_host[len] = '\0';
            }
            if (atoi(colon + 1) > 0) {
                peer_port = atoi(colon + 1);
            }
        } else {
            snprintf(peer_host, sizeof(peer_host), "%s", env_peer);
        }
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return;
    }
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return;
    }
    memset(&s_lt_peer, 0, sizeof(s_lt_peer));
    s_lt_peer.sin_family = AF_INET;
    s_lt_peer.sin_port = htons((uint16_t)peer_port);
    inet_pton(AF_INET, peer_host, &s_lt_peer.sin_addr);
    s_lt_fd = fd;
}

static void lt_tx(const uint8_t *frame, int len)
{
    if (s_lt_fd >= 0 && frame && len >= 3) {
        (void)sendto(s_lt_fd, frame, (size_t)len, 0, (const struct sockaddr *)&s_lt_peer, sizeof(s_lt_peer));
    }
}

static void lt_poll(void)
{
    lt_open();
    if (s_lt_fd < 0) {
        return;
    }
    uint8_t buf[608];
    ssize_t n = recvfrom(s_lt_fd, buf, sizeof(buf), 0, NULL, NULL);
    if (n >= 3) {
        mac_localtalk_receive(buf, (int)n);
    }
}

static void lt_close(void)
{
    if (s_lt_fd >= 0) {
        close(s_lt_fd);
        s_lt_fd = -1;
    }
    s_lt_opened = false;
}
#else
static void lt_tx(const uint8_t *frame, int len) { (void)frame; (void)len; }
static void lt_poll(void) {}
static void lt_close(void) {}
#endif

/* ---- Z8530 SCC serial over TCP: Modem (ch 1) -> 2330, Printer (ch 0) -> 2331 ---- */
static struct {
    emu_socket_t listen, client;
    uint16_t port;
    bool opened;
} s_scc_tcp[2] = {
    { EMU_NO_SOCKET, EMU_NO_SOCKET, 2331, false },  /* Channel B: Printer */
    { EMU_NO_SOCKET, EMU_NO_SOCKET, 2330, false },  /* Channel A: Modem */
};

static void scc_tx(int channel, uint8_t byte)
{
    if (channel >= 0 && channel < 2 && s_scc_tcp[channel].client != EMU_NO_SOCKET) {
        (void)emu_net_send(s_scc_tcp[channel].client, &byte, 1);
    }
}

static void scc_poll(void)
{
    for (int ch = 0; ch < 2; ch++) {
        if (!s_scc_tcp[ch].opened) {
            s_scc_tcp[ch].opened = true;
            emu_socket_t fd = emu_net_listen(false, s_scc_tcp[ch].port, 1);
            if (fd != EMU_NO_SOCKET) {
                emu_net_nonblocking(fd);
                s_scc_tcp[ch].listen = fd;
            }
        }
        if (s_scc_tcp[ch].listen != EMU_NO_SOCKET && s_scc_tcp[ch].client == EMU_NO_SOCKET) {
            emu_socket_t c = emu_net_accept(s_scc_tcp[ch].listen);
            if (c != EMU_NO_SOCKET) {
                emu_net_nonblocking(c);
                s_scc_tcp[ch].client = c;
            }
        }
        if (s_scc_tcp[ch].client != EMU_NO_SOCKET) {
            uint8_t buf[64];
            int n = emu_net_recv(s_scc_tcp[ch].client, buf, sizeof(buf));
            if (n == 0 || n == -1) {
                emu_net_close(s_scc_tcp[ch].client);
                s_scc_tcp[ch].client = EMU_NO_SOCKET;
            } else {
                for (int i = 0; i < n; i++) {
                    mac_serial_receive(ch, buf[i]);
                }
            }
        }
    }
}

static void scc_close(void)
{
    for (int ch = 0; ch < 2; ch++) {
        if (s_scc_tcp[ch].client != EMU_NO_SOCKET) {
            emu_net_close(s_scc_tcp[ch].client);
            s_scc_tcp[ch].client = EMU_NO_SOCKET;
        }
        if (s_scc_tcp[ch].listen != EMU_NO_SOCKET) {
            emu_net_close(s_scc_tcp[ch].listen);
            s_scc_tcp[ch].listen = EMU_NO_SOCKET;
        }
        s_scc_tcp[ch].opened = false;
    }
}

static void run_frame(void)
{
    scc_poll();
    lt_poll();
    mac_run_frame();
}

static void on_shutdown(void)
{
    every_second();
    mac_scsi_flush();
    scc_close();
    lt_close();
}

static void disk_ejected(int drive)
{
    disks_ejected(drive);
}

/* ---- Starting ---- */

static bool start(void)
{
    uint32_t rom_size;
    if (s_cfg.rom_copy == NULL ||
        !rom_store_load(settings.model, s_cfg.rom_copy, &rom_size, &s_rom_name)) {
        static char message[1400];
        snprintf(message, sizeof(message), "No %s ROM: copy it into %s (as %s.rom, or any name).",
                 model_full[settings.model], emu_rom_dir(), rom_files[settings.model]);
        emu_set_message(message);
        return false;
    }
    uint32_t ram_size = ram_wanted();
    if (s_cfg.ram == NULL || s_cfg.ram_size != ram_size) {
        free(s_cfg.ram);
        s_cfg.ram = malloc(ram_size);
        if (s_cfg.ram == NULL) {
            EMU_LOGE(TAG, "no %u KB for the Mac RAM", (unsigned)(ram_size / 1024));
            emu_set_message("Not enough memory: see the log.");
            return false;
        }
        s_cfg.ram_size = ram_size;
    }
    s_cfg.rom = s_cfg.rom_copy;     /* patched in place */
    s_cfg.rom_size = rom_size;
    s_cfg.pram = s_pram;
    s_cfg.pram_changed = pram_changed;
    s_cfg.disk_ejected = disk_ejected;
    s_cfg.serial_tx = scc_tx;
    s_cfg.localtalk_tx = lt_tx;
    if (!mac_init(&s_cfg)) {
        emu_set_message("The ROM could not be prepared: see the log.");
        return false;
    }
    return true;
}

static bool halted(void)
{
    mac_status_t s;
    mac_get_status(&s);
    return s.halted;
}

static void screen_mode(emu_screen_t *mode)
{
    mode->width = MAC_SCREEN_WIDTH;
    mode->height = MAC_SCREEN_HEIGHT;
    mode->hz = MAC_SCREEN_HZ;
}

/* ---- Keyboard, mouse, touch ---- */

/* HID keyboard usages 0x00-0x67 to Mac key codes (US positions); K() marks
 * an entry (Mac key code 0 is A), 0 = no Mac key
 */
#define K(code)     ((code) | 0x80)
static const uint8_t usage_to_mac[0x68] = {
    [0x04] = K(0x00), [0x05] = K(0x0B), [0x06] = K(0x08), [0x07] = K(0x02),     /* a b c d */
    [0x08] = K(0x0E), [0x09] = K(0x03), [0x0A] = K(0x05), [0x0B] = K(0x04),     /* e f g h */
    [0x0C] = K(0x22), [0x0D] = K(0x26), [0x0E] = K(0x28), [0x0F] = K(0x25),     /* i j k l */
    [0x10] = K(0x2E), [0x11] = K(0x2D), [0x12] = K(0x1F), [0x13] = K(0x23),     /* m n o p */
    [0x14] = K(0x0C), [0x15] = K(0x0F), [0x16] = K(0x01), [0x17] = K(0x11),     /* q r s t */
    [0x18] = K(0x20), [0x19] = K(0x09), [0x1A] = K(0x0D), [0x1B] = K(0x07),     /* u v w x */
    [0x1C] = K(0x10), [0x1D] = K(0x06),                                   /* y z */
    [0x1E] = K(0x12), [0x1F] = K(0x13), [0x20] = K(0x14), [0x21] = K(0x15),     /* 1 2 3 4 */
    [0x22] = K(0x17), [0x23] = K(0x16), [0x24] = K(0x1A), [0x25] = K(0x1C),     /* 5 6 7 8 */
    [0x26] = K(0x19), [0x27] = K(0x1D),                                   /* 9 0 */
    [0x28] = K(0x24),      /* Return */
    [0x29] = K(0x35),      /* Esc */
    [0x2A] = K(0x33),      /* Backspace -> Delete */
    [0x2B] = K(0x30),      /* Tab */
    [0x2C] = K(0x31),      /* Space */
    [0x2D] = K(0x1B),      /* - */
    [0x2E] = K(0x18),      /* = */
    [0x2F] = K(0x21),      /* [ */
    [0x30] = K(0x1E),      /* ] */
    [0x31] = K(0x2A),      /* \ */
    [0x32] = K(0x2A),      /* non-US # */
    [0x33] = K(0x29),      /* ; */
    [0x34] = K(0x27),      /* ' */
    [0x35] = K(0x32),      /* ` */
    [0x36] = K(0x2B),      /* , */
    [0x37] = K(0x2F),      /* . */
    [0x38] = K(0x2C),      /* / */
    [0x39] = K(0x39),      /* Caps Lock */
    [0x3A] = K(0x7A), [0x3B] = K(0x78), [0x3C] = K(0x63), [0x3D] = K(0x76),     /* F1-F4 */
    [0x3E] = K(0x60), [0x3F] = K(0x61), [0x40] = K(0x62), [0x41] = K(0x64),     /* F5-F8 */
    [0x42] = K(0x65), [0x43] = K(0x6D), [0x44] = K(0x67), [0x45] = K(0x6F),     /* F9-F12 */
    [0x46] = K(0x69), [0x47] = K(0x6B), [0x48] = K(0x71),                    /* F13-F15 */
    [0x49] = K(0x72),      /* Insert -> Help */
    [0x4A] = K(0x73),      /* Home */
    [0x4B] = K(0x74),      /* Page Up */
    [0x4C] = K(0x75),      /* Delete -> forward delete */
    [0x4D] = K(0x77),      /* End */
    [0x4E] = K(0x79),      /* Page Down */
    [0x4F] = K(0x7C),      /* Right */
    [0x50] = K(0x7B),      /* Left */
    [0x51] = K(0x7D),      /* Down */
    [0x52] = K(0x7E),      /* Up */
    [0x53] = K(0x47),      /* Num Lock -> Clear */
    [0x54] = K(0x4B),      /* keypad / */
    [0x55] = K(0x43),      /* keypad * */
    [0x56] = K(0x4E),      /* keypad - */
    [0x57] = K(0x45),      /* keypad + */
    [0x58] = K(0x4C),      /* keypad Enter */
    [0x59] = K(0x53), [0x5A] = K(0x54), [0x5B] = K(0x55),                    /* keypad 1 2 3 */
    [0x5C] = K(0x56), [0x5D] = K(0x57), [0x5E] = K(0x58),                    /* keypad 4 5 6 */
    [0x5F] = K(0x59), [0x60] = K(0x5B), [0x61] = K(0x5C),                    /* keypad 7 8 9 */
    [0x62] = K(0x52),      /* keypad 0 */
    [0x63] = K(0x41),      /* keypad . */
#ifdef __APPLE__
    [0x64] = K(0x32),      /* Apple ISO ` ~ (left of Z) */
#else
    [0x64] = K(0x0A),      /* non-US \ (ISO key left of Z) */
#endif
    [0x67] = K(0x51),      /* keypad = */
};

/* Modifier usages $E0-$E7: LCtrl LShift LAlt LGUI RCtrl RShift RAlt RGUI ->
 * Control, Shift, Option, Command (one key each on the Mac)
 */
static const uint8_t modifier_to_mac[8] = { 0x3B, 0x38, 0x3A, 0x37, 0x3B, 0x38, 0x3A, 0x37 };

static uint8_t s_modifiers;

static void hid_key(uint8_t usage, bool pressed)
{
    if (usage >= 0xE0 && usage <= 0xE7) {
        int bit = usage - 0xE0;
        uint8_t code = modifier_to_mac[bit];
        uint8_t mask = 0;
        for (int i = 0; i < 8; i++) {
            mask |= modifier_to_mac[i] == code ? 1u << i : 0;
        }
        bool was = (s_modifiers & mask) != 0;
        s_modifiers = pressed ? s_modifiers | (1u << bit) : s_modifiers & ~(1u << bit);
        bool now = (s_modifiers & mask) != 0;
        if (was != now) {
            mac_key(code, now);
        }
        return;
    }
    if (usage < sizeof(usage_to_mac) && usage_to_mac[usage]) {
        mac_key(usage_to_mac[usage] & 0x7F, pressed);
    }
}

/* A Bluetooth mouse, and the touch screen as a touchpad (the runtime's:
 * its moves come in the Mac's pixels, a count each)
 */
static void hid_mouse(int dx, int dy, uint8_t buttons)
{
    /* The Mac has one button: any of them (the touchpad's long press holds it) */
    mac_mouse(dx, dy, buttons != 0);
}

/* ---- Setup screen choices ---- */

static const char *const ram_names[] = { "1 MB", "2 MB", "4 MB", "" };
static const uint16_t ram_sizes[] = { 1024, 2048, 4096 };

static int model_get(void)
{
    return settings.model;
}

static void model_set(int i)
{
    if (i >= MAC_MODEL_PLUS && i <= MAC_MODEL_CLASSIC) {
        settings.model = i;
        settings_save();
    }
}

static int ram_get(void)
{
    return settings.ram_kb >= 4096 ? 2 : settings.ram_kb >= 2048 ? 1 : 0;
}

static void ram_set(int i)
{
    if (i >= 0 && i < 3) {
        settings.ram_kb = ram_sizes[i];
        settings_save();
    }
}

static const emu_choice_t choices[] = {
    { "Model", model_names, model_get, model_set, false },
    { "Memory", ram_names, ram_get, ram_set, false },
};

/* ---- Disks ---- */

#define DRIVE_SCSI  MAC_DRIVES
#define DRIVES      (MAC_DRIVES + 1)

static const char *const extensions[] = {
    ".dsk", ".img", ".image", ".dc42", ".woz", ".hfv", ".hda", ".iso", ".toast", NULL,
};
static const char *const drive_names[DRIVES] = { "Drive 1", "Drive 2", "Drive 3", "SCSI 0" };
static const disks_size_t sizes[] = {
    { 800 * 1024, "800 KB floppy" },
    { 1440 * 1024, "1.4 MB floppy" },
    { 20 * 1024 * 1024, "20 MB hard disk" },
    { 100 * 1024 * 1024, "100 MB hard disk" },
    { 500 * 1024 * 1024, "500 MB hard disk" },
};

static bool disk_insert(int drive, const char *path)
{
    return drive == DRIVE_SCSI ? mac_scsi_insert(path) : mac_disk_insert(drive, path);
}

static void disk_eject(int drive)
{
    if (drive == DRIVE_SCSI) {
        mac_scsi_eject();
    } else {
        mac_disk_eject(drive);
    }
}

static const char *disk_path(int drive)
{
    return drive == DRIVE_SCSI ? mac_scsi_path() : mac_disk_path(drive);
}

static bool disk_write_protected(int drive)
{
    return drive == DRIVE_SCSI ? false : mac_disk_write_protected(drive);
}

static const disks_config_t disks = {
    .folder = "mac",
    .extensions = extensions,
    .description = "Disk images (.DSK, .IMG, .IMAGE, .HFV, .ISO; SCSI 0 for HD SC Setup)",
    .title = "Disks",
    .button = "Disks",
    .nvs_namespace = "disks",
    .drives = DRIVES,
    .drive_names = drive_names,
    .new_prefix = "BLANK",
    .new_extension = ".dsk",
    .sizes = sizes,
    .size_count = sizeof(sizes) / sizeof(sizes[0]),
    .max_upload = 2000ull * 1024 * 1024,
    .insert = disk_insert,
    .eject = disk_eject,
    .path = disk_path,
    .write_protected = disk_write_protected,
    .create = mac_disk_create,
};

/* ---- Status ---- */

static void size_text(char *buf, size_t len, uint64_t bytes)
{
    if (bytes >= 1024 * 1024 && bytes % (1024 * 1024) == 0) {
        snprintf(buf, len, "%llu MB", (unsigned long long)(bytes >> 20));
    } else if (bytes >= 1024 * 1024) {
        snprintf(buf, len, "%.1f MB", bytes / 1048576.0);
    } else {
        snprintf(buf, len, "%llu KB", (unsigned long long)(bytes >> 10));
    }
}

/* The machine card on the web page: the chips' state now, from the core's
 * mac_get_chips() (plain values, read on the web server's task). The whole
 * /api/status reply has 4 KB (esp32emu's STATUS_SIZE): the rows are short.
 */
static void status_rows(emu_json_t *j)
{
    static char text[512];              /* (the web server's task: not on its stack) */
    size_t n;
    mac_status_t s;
    mac_chips_status_t c;
    mac_get_status(&s);
    mac_get_chips(&c);
    bool plus = mac_model() == MAC_MODEL_PLUS;
    unsigned long ram_mb = s_cfg.ram_size >> 20;

    snprintf(text, sizeof(text), "%s: a 68000 at 7.83 MHz, %lu MB RAM, %s", model_full[mac_model()], ram_mb,
             plus ? "keyboard and mouse ports" : "ADB");
    emu_json_row(j, "System", text);

    /* The checksum in the ROM's first long word names it */
    snprintf(text, sizeof(text), "%s, %lu KB at $400000, checksum $%04X%04X; the .Sony driver ours",
             s_rom_name ? s_rom_name : "?", (unsigned long)(s_cfg.rom_size / 1024), mac_peek16(0x400000),
             mac_peek16(0x400002));
    emu_json_row(j, "ROM", text);

    snprintf(text, sizeof(text), "RAM $000000-$%06lX, ROM $400000, SCSI $580000, SCC $9FFFF8/$BFFFF9, IWM $DFE1FF, "
             "VIA $EFE1FE%s", (unsigned long)(s_cfg.ram_size - 1),
             c.overlay ? "; the overlay on: ROM at 0, RAM at $600000" : "");
    emu_json_row(j, "Memory", text);
    uint32_t ram_free, system_free;
    if (mac_ram_free(&ram_free, &system_free)) {
        snprintf(text, sizeof(text), "%lu KB of %lu MB <span class=\"dim\">(system heap %lu KB free)</span>",
                 (unsigned long)(ram_free / 1024), ram_mb, (unsigned long)(system_free / 1024));
        emu_json_row_bar(j, "Free RAM", text, 100 - (int)((uint64_t)ram_free * 100 / s_cfg.ram_size));
    }

    /* VIA PA6 picks the screen buffer, PA3 the sound buffer, PA0-2 the
     * volume; PB7 high turns the sound off
     */
    snprintf(text, sizeof(text), "%d × %d, black and white, 60.15 Hz; the %s screen buffer at $%06lX",
             MAC_SCREEN_WIDTH, MAC_SCREEN_HEIGHT, (c.via_a & 0x40) ? "main" : "alternate", (unsigned long)c.screen);
    emu_json_row(j, "Screen", text);

    n = snprintf(text, sizeof(text), "%s, volume %u of 7", (c.via_b & 0x80) ? "Off (VIA PB7)" : "On", c.via_a & 7);
    if (c.via_b & 0x80) {
        /* (off: whatever the buffer holds isn't heard) */
    } else if (c.sound_max == c.sound_min) {
        n += snprintf(text + n, sizeof(text) - n, ", silent");
    } else if (c.sound_hz) {
        n += snprintf(text + n, sizeof(text) - n, ", a tone of about %u Hz", c.sound_hz);
    } else {
        n += snprintf(text + n, sizeof(text) - n, ", sounding");
    }
    snprintf(text + n, sizeof(text) - n, "; the %s sound buffer at $%06lX (one byte a line, 22.25 kHz)",
             (c.via_a & 0x08) ? "main" : "alternate", (unsigned long)c.sound);
    emu_json_row(j, "Sound", text);

    if (c.overlay) {
        n = snprintf(text, sizeof(text), "Button %s", c.button ? "down" : "up");
    } else {
        n = snprintf(text, sizeof(text), "Pointer at %d, %d, button %s", c.pointer_x, c.pointer_y,
                     c.button ? "down" : "up");
    }
    snprintf(text + n, sizeof(text) - n, plus ? "; the mouse on the VIA and SCC" : "; ADB mouse at address 3");
    emu_json_row(j, "Mouse", text);

    emu_json_row(j, "Keyboard", plus ? "By position: Alt Option, Windows Command, Backspace Delete; the keypad and "
                 "arrows (a Plus keyboard has no F-keys or Help)" :
                 "By position (ADB): Ctrl Control, Alt Option, Windows Command, Backspace Delete, Delete forward "
                 "delete, Insert Help, Num Lock Clear, Print Screen, Scroll Lock, Pause F13-F15");

    /* Levels: the VIA 1, the SCC 2, the interrupt switch 4 */
    static const char *const via_names[7] = {
        "one-second", "VBL", NULL, "CB2", "CB1", "timer 2", "timer 1",
    };
    unsigned mask = (s.sr >> 8) & 7;
    n = snprintf(text, sizeof(text), "Mask %u (%s); VIA:", mask,
                 mask < 1 ? "VIA, SCC, switch on" : mask < 2 ? "SCC, switch on" : mask < 4 ? "switch on" : "all off");
    int listed = 0;
    for (int i = 0; i < 7 && n < sizeof(text); i++) {
        if (c.via_enabled & (1 << i)) {
            n += snprintf(text + n, sizeof(text) - n, "%s %s", listed++ ? "," : "",
                          via_names[i] ? via_names[i] : plus ? "keyboard" : "ADB");
        }
    }
    if (n < sizeof(text)) {
        snprintf(text + n, sizeof(text) - n, "%s; SCC %s", listed ? "" : " none", c.scc_interrupts ? "on" : "off");
    }
    emu_json_row(j, "Interrupts", text);

    /* The clock chip: seconds since 1904 in local time (2082844800 to 1970) */
    time_t when = (time_t)c.time - 2082844800;
    struct tm tm;
    gmtime_r(&when, &tm);
    n = snprintf(text, sizeof(text), "The clock chip: %04d-%02d-%02d %02d:%02d:%02d ", tm.tm_year + 1900,
                 tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    if (c.clock_offset) {
        /* What the Mac set it to, from the computer's time */
        long long o = c.clock_offset, a = o < 0 ? -o : o;
        snprintf(text + n, sizeof(text) - n, "(set %+lld %s from the computer's); 256 bytes of PRAM",
                 a < 120 ? o : a < 7200 ? o / 60 : a < 172800 ? o / 3600 : o / 86400,
                 a < 120 ? "s" : a < 7200 ? "min" : a < 172800 ? "h" : "days");
    } else {
        snprintf(text + n, sizeof(text) - n, "(the computer's time); 256 bytes of PRAM");
    }
    emu_json_row(j, "Clock", text);

    emu_json_row(j, "Disks", "Drives 1-3 through our .Sony driver (.Disk over 1.4 MB): raw, Disk Copy 4.2, WOZ and "
                 "partitioned images; SCSI 0: real NCR 5380 SCSI disk (APPLE HD SC 40)");
    emu_json_row(j, "Ports", "SCSI: NCR 5380 (ID 0); SCC serial: Modem TCP 2330, Printer TCP 2331; "
                 "LocalTalk: SDLC over UDP 2336");
}

static void status(emu_json_t *j, int section)
{
    char text[160];
    if (section == EMU_STATUS_ROWS) {
        status_rows(j);
        return;
    }
    mac_disk_status_t ds;
    mac_disk_status(&ds);
    for (int d = 0; d < MAC_DRIVES; d++) {
        const char *name = disks_name(d);
        size_text(text, sizeof(text), mac_disk_size(d));
        uint64_t free_bytes = 0, size = 0;
        mac_disk_space(d, &free_bytes, &size);
        emu_json_drive_space(j, drive_names[d], name, mac_disk_write_protected(d), ds.light == d,
                             ds.reads[d], ds.writes[d], name ? text : NULL, free_bytes, size);
    }
    {
        const char *name = disks_name(DRIVE_SCSI);
        uint32_t reads = 0, writes = 0;
        bool active = false;
        mac_scsi_status(&reads, &writes, &active);
        size_text(text, sizeof(text), mac_scsi_size());
        emu_json_drive_space(j, drive_names[DRIVE_SCSI], name, false, active, reads, writes,
                             name ? text : NULL, 0, 0);
    }
}

/* ---- Console ---- */

static void console_info(char *buf, size_t len)
{
    mac_status_t s;
    mac_get_status(&s);
    snprintf(buf, len, "frames %lu PC $%06lx SR $%04x Ticks %lu%s", (unsigned long)s.frames,
             (unsigned long)s.pc, s.sr, (unsigned long)s.ticks, s.halted ? " HALTED" : "");
}

/*   k <hex>            tap Mac key code <hex> (e.g. 24 Return)
 *   K <hex> <0|1>      Mac key code down (1) or up (0)
 *   m <dx> <dy> <btn>  move the mouse, button 0/1
 *   p <x> <y> <btn>    pointer at screen position x, y
 *   R <model> <ram KB> restart as model 0 Plus, 1 SE, 2 Classic with that RAM
 *   n                  the programmer's interrupt switch
 *   T <text>           type it (\n Return; the US layout's keys), after what's
 *                      still being typed
 */
static bool console_command(const char *line)
{
    switch (line[0]) {
    case 'T': {
        char text[256];
        const char *s = line + 1;
        while (*s == ' ') {
            s++;
        }
        size_t n = 0;
        for (; *s && n < sizeof(text) - 1; s++) {
            if (s[0] == '\\' && s[1] == 'n') {
                text[n++] = '\n';
                s++;
            } else {
                text[n++] = *s;
            }
        }
        text[n] = 0;
        mac_type(text);
        return true;
    }
    case 'k': {
        unsigned code = strtoul(line + 1, NULL, 16);
        mac_key(code, true);
        usleep((80) * 1000);
        mac_key(code, false);
        return true;
    }
    case 'K': {
        unsigned code = 0, down = 0;
        if (sscanf(line + 1, "%x %u", &code, &down) == 2) {
            mac_key(code, down);
        }
        return true;
    }
    case 'm': {
        int dx = 0, dy = 0, button = 0;
        sscanf(line + 1, "%d %d %d", &dx, &dy, &button);
        mac_mouse(dx, dy, button);
        return true;
    }
    case 'p': {
        int x = 0, y = 0, button = 0;
        sscanf(line + 1, "%d %d %d", &x, &y, &button);
        mac_mouse_position(x, y, button);
        return true;
    }
    case 'R': {
        int model = 0, ram_kb = 0;
        if (sscanf(line + 1, "%d %d", &model, &ram_kb) == 2 && model >= 0 && model <= 2 &&
            (ram_kb == 1024 || ram_kb == 2048 || ram_kb == 4096)) {
            settings.model = model;
            settings.ram_kb = ram_kb;
            settings_save();
            emu_restart();
        }
        return true;
    }
    case 'n':
        mac_interrupt_switch();
        return true;
    default:
        return false;
    }
}

/* ---- The machine ---- */

/* esp32mac's main/web/macfiles.js, built in (macfiles_js.h): StuffIt,
 * Compact Pro, BinHex and MacBinary files dropped on the web page become HFS
 * disk images in the browser
 */

static const emu_machine_t machine = {
    .name = "Macintosh",
    .short_name = "Mac",
    .view_width = 898,          /* 512 x 342 at 600 / 342, square pixels */
    .scale = EMU_SCALE_SMOOTH,
    .reserve_memory = reserve_memory,
    .start = start,
    .reset = mac_reset,
    .run_frame = run_frame,
    .halted = halted,
    .screen_mode = screen_mode,
    .screen_signature = mac_screen_signature,
    .render_line = mac_render_line_rgb565,
    .audio_hz = MAC_AUDIO_HZ,
    .audio_enable = mac_audio_enable,
    .audio_render = mac_audio_render,
    .audio_pending = mac_audio_pending,
    .hid_key = hid_key,
    .hid_mouse = hid_mouse,
    .touchpad = hid_mouse,
    .choices = choices,
    .choice_count = 2,
    .disks = &disks,
    .web_script = (const char *)macfiles_js,
    .web_script_end = (const char *)macfiles_js + MACFILES_JS_SIZE,
    .status = status,
    .console_info = console_info,
    .console_command = console_command,
    .typing = mac_typing,
    .every_second = every_second,
    .shutdown = on_shutdown,
};

int main(int argc, char **argv)
{
    return emu_main(&machine, argc, argv);
}

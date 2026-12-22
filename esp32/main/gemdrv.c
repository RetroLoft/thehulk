// GEMDRIVE emulation, see gemdrv.h. The command handlers follow gemdrvemul.c of
// SideTNFS-Firmware: same shared memory layout, same word order (shadow.h).
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "floppy.h"
#include "gemdrv.h"
#include "gemdrv_fs.h"
#include "gemdrv_layout.h"
#include "netbridge.h"
#include "settings.h"
#include "status_led.h"
#include "wifi.h"
#include "shadow.h"

static const char *TAG = "gemdrv";

#define ATARI_ROM4_START  0xFA0000

// Token polls before a GEMDRIVE command times out (measured on the Falcon: 730000 polls/s)
#define SYNC_TIMEOUT_68000  0x000FFFFF
#define SYNC_TIMEOUT_68030  0x00500000

static uint32_t random_token;
static uint16_t s_slot_drive[GEMDRIVE_MAX_RUNTIME_DRIVES];
static int s_slot_count;
static bool s_restart;
static bool s_y2k_patch;
static bool s_floppy_hooks;     // this boot the Atari installed the floppy hooks
static bool s_cpu_cache;        // a TT or Falcon: code on the stack needs a cache flush

static uintptr_t shared(void)
{
    return shadow_base() + SHADOW_ROM3;
}

static void set_shared_var(uint32_t index, uint32_t value)
{
    uintptr_t m = shared();
    *((volatile uint16_t *)(m + GEMDRVEMUL_SHARED_VARIABLES + index * 4 + 2)) = value & 0xFFFF;
    *((volatile uint16_t *)(m + GEMDRVEMUL_SHARED_VARIABLES + index * 4)) = value >> 16;
}

// The read check of TOS 4 (the Falcon): GEMDRIVE adds up each read block and copies it again
// from the cartridge when the sum is not the one given here. It reports every wrong sum
// ('RC', see debug_command), so the log shows whether the check still catches anything.
static bool s_rc_on;                    // SHARED_VARIABLE_READ_CHECK is set
static uint32_t s_rc_blocks, s_rc_wrong, s_rc_next_mb = 16;
static uint64_t s_rc_bytes;
static volatile bool s_rc_fault;        // test: the next sum is wrong, until GEMDRIVE reports it
static bool s_rc_fix;
static uint16_t s_rc_good;

void gemdrv_read_check_test(void)
{
    s_rc_fault = true;
    ESP_LOGW(TAG, "read check test: the next block read gets a wrong sum once");
}

static void read_chk_publish(uint16_t chk, uint32_t bytes)
{
    if (s_rc_on) {
        s_rc_blocks++;
        s_rc_bytes += bytes;
        if (s_rc_bytes >= (uint64_t)s_rc_next_mb << 20) {
            ESP_LOGI(TAG, "read check: %lu blocks, %lu MB, %lu copied again", (unsigned long)s_rc_blocks,
                     (unsigned long)(s_rc_bytes >> 20), (unsigned long)s_rc_wrong);
            s_rc_next_mb *= 2;
        }
        if (s_rc_fault) {
            s_rc_fault = false;
            s_rc_fix = true;
            s_rc_good = chk;
            chk ^= 1;
        }
    }
    set_shared_var(SHARED_VARIABLE_READ_CHK, chk);
}

// 'RC' from GEMDRIVE: a block did not match its sum and is copied again (or an error, when
// no copies are left)
static void read_check_report(uint32_t d3, uint32_t d4)
{
    s_rc_wrong++;
    unsigned left = d3 & 0xFF;
    ESP_LOGW(TAG, "read check: %s block wrong, sum %04lx in RAM, %04lx sent; %s (%lu of %lu blocks)%s",
             (d3 >> 8 & 0xFF) ? "floppy" : "Fread", (unsigned long)(d4 >> 16), (unsigned long)(d4 & 0xFFFF),
             left ? "copied again" : "no copies left, error", (unsigned long)s_rc_wrong,
             (unsigned long)s_rc_blocks, s_rc_fix ? " - test" : "");
    if (s_rc_fix) {                     // the test: the next copy gets the right sum
        s_rc_fix = false;
        set_shared_var(SHARED_VARIABLE_READ_CHK, s_rc_good);
    }
}

static bool s_wr_unconfirmed;           // a write block came, its WRITE_BUFF_CHECK not yet

static void write_random_token(void)
{
    *((volatile uint32_t *)(shared() + GEMDRVEMUL_RANDOM_TOKEN)) = random_token;
}

// A string from the payload of a send_write_sync command: the buffer follows the
// d3/d4/d5 registers, two characters per word, the first one in the high byte
static void payload_string(const hulk_packet_t *pkt, char *out, size_t size)
{
    const uint16_t *w = pkt->words + 2 + 6;
    size_t words = (pkt->size + 1) / 2;
    size_t n = 0;
    for (size_t i = 0; 2 + 6 + i < words && n + 1 < size; i++) {
        char c[2] = { (char)(w[i] >> 8), (char)(w[i] & 0xff) };
        for (int k = 0; k < 2 && n + 1 < size; k++) {
            if (!c[k]) {
                out[n] = 0;
                return;
            }
            out[n++] = c[k];
        }
    }
    out[n] = 0;
}

// Writes a string the Atari reads byte by byte (bytes swapped within each word)
static void write_string(uint32_t offset, const char *s, size_t size)
{
    uint8_t *p = (uint8_t *)shared();
    for (size_t i = 0; i < size; i++) {
        p[(offset + i) ^ 1] = *s;
        if (*s)
            s++;
    }
}

// GEMDRIVE sends the TOS crash area $380-$3FF at every start (after the d3-d5 header):
// $380 proc_lives = $12345678 when valid, $384 d0-d7, $3A4 a0-a7, $3C4 exception
// number (first byte), $3C8 usp, $3CC the first 16 words of the supervisor stack
static void log_crash_info(const hulk_packet_t *pkt)
{
    const uint16_t *w = pkt->words + 2 + 6;     // word i = address $380 + 2 * i
    if ((pkt->size + 1) / 2 < 2 + 6 + 64)
        return;
    uint32_t magic = ((uint32_t)w[0] << 16) | w[1];
    if (magic != 0x12345678) {
        ESP_LOGI(TAG, "no crash recorded (proc_lives %08lx)", (unsigned long)magic);
        return;
    }
#define L(i) (((uint32_t)w[i] << 16) | w[(i) + 1])
    const uint16_t *stk = w + 0x26;             // $3CC
    unsigned vec = w[0x22] >> 8;                // $3C4
    ESP_LOGW(TAG, "last crash: exception %u (%u bombs), SR %04x, PC %08lx, frame format %X",
             vec, vec, stk[0], (unsigned long)(((uint32_t)stk[1] << 16) | stk[2]), stk[3] >> 12);
    if ((stk[3] >> 12) == 0xA || (stk[3] >> 12) == 0xB)
        ESP_LOGW(TAG, "bus error: SSW %04x, data fault address %08lx", stk[5],
                 (unsigned long)(((uint32_t)stk[8] << 16) | stk[9]));
    ESP_LOGW(TAG, "d0-d3 %08lx %08lx %08lx %08lx  d4-d7 %08lx %08lx %08lx %08lx",
             (unsigned long)L(2), (unsigned long)L(4), (unsigned long)L(6), (unsigned long)L(8),
             (unsigned long)L(10), (unsigned long)L(12), (unsigned long)L(14), (unsigned long)L(16));
    ESP_LOGW(TAG, "a0-a3 %08lx %08lx %08lx %08lx  a4-a7 %08lx %08lx %08lx %08lx  usp %08lx",
             (unsigned long)L(18), (unsigned long)L(20), (unsigned long)L(22), (unsigned long)L(24),
             (unsigned long)L(26), (unsigned long)L(28), (unsigned long)L(30), (unsigned long)L(32),
             (unsigned long)L(0x24));
    char line[100];
    size_t len = 0;
    for (int i = 0; i < 16; i++)
        len += snprintf(line + len, sizeof(line) - len, " %04x", stk[i]);
    ESP_LOGW(TAG, "stack:%s", line);
#undef L
}

// Diagnostics: GEMDRIVE sends the TOS ROM ($E00000-$E7FFFF) in blocks of 2 KB when
// SHARED_VARIABLE_DUMP_TOS is set. Once per ESP32 start: printed as hex lines
// "TOS <address> <32 bytes>" by a task on the second core, the Atari does not wait for it.
#ifndef TOS_DUMP
#define TOS_DUMP   0         // 1: dump the ROM (done for TOS 4.04, 2026-11-02)
#endif
#define TOS_START  0xE00000
#define TOS_SIZE   0x80000

static uint8_t *s_tos;
static bool s_tos_done;

static void tos_print_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(5000));             // after the boot messages
    printf("TOS dump start\n");
    for (uint32_t off = 0; off < TOS_SIZE; off += 32) {
        printf("TOS %06lx ", (unsigned long)(TOS_START + off));
        for (int i = 0; i < 32; i++)
            printf("%02x", s_tos[off + i]);
        printf("\n");
        if ((off & 0x3ff) == 0x3e0)
            vTaskDelay(1);
    }
    printf("TOS dump end, crc32 %08lx\n", (unsigned long)esp_rom_crc32_le(0, s_tos, TOS_SIZE));
    vTaskDelete(NULL);
}

static void tos_block(uint32_t addr, const uint16_t *w, unsigned bytes)
{
    if (s_tos_done || addr < TOS_START || addr + bytes > TOS_START + TOS_SIZE)
        return;
    if (!s_tos)
        s_tos = heap_caps_malloc(TOS_SIZE, MALLOC_CAP_SPIRAM);
    if (!s_tos)
        return;
    uint8_t *p = s_tos + (addr - TOS_START);
    for (unsigned i = 0; i < bytes / 2; i++) {
        p[2 * i] = w[i] >> 8;
        p[2 * i + 1] = w[i] & 0xFF;
    }
    if (addr + bytes == TOS_START + TOS_SIZE) {
        s_tos_done = true;
        set_shared_var(SHARED_VARIABLE_DUMP_TOS, 0);
        ESP_LOGI(TAG, "TOS ROM received");
        xTaskCreatePinnedToCore(tos_print_task, "tosdump", 4096, NULL, 1, NULL, 1);
    }
}

// Diagnostics: a file call reported by GEMDRIVE's hook (trace_call in gemdrive.s). The
// Fread buffer is only filled after the call, so it is sent with the next Fclose.
static void log_trace(const hulk_packet_t *pkt, unsigned opcode)
{
    uint32_t arg1 = ((uint32_t)pkt->words[5] << 16) | pkt->words[4];
    uint32_t arg2 = ((uint32_t)pkt->words[7] << 16) | pkt->words[6];
    const uint16_t *w = pkt->words + 8;
    unsigned bytes = pkt->size > 16 ? (pkt->size - 16) & ~1u : 0;
    char text[520];
    unsigned n = 0;
    for (unsigned i = 0; i < bytes && n < sizeof(text) - 1; i++) {
        uint8_t c = i & 1 ? w[i / 2] & 0xFF : w[i / 2] >> 8;
        if (!c && opcode != 0x3E)
            break;
        text[n++] = c >= 32 && c < 127 ? c : '.';
    }
    text[n] = 0;
    switch (opcode) {
    case 0x3B:
        ESP_LOGI(TAG, "trace Dsetpath \"%s\" (AES rez %lu, change %lu, mode %04lx, video %04lx)", text,
                 (unsigned long)(arg2 >> 16), (unsigned long)(arg2 & 0xFFFF),
                 (unsigned long)(arg1 >> 16), (unsigned long)(arg1 & 0xFFFF));
        break;
    case 0x3D:
        ESP_LOGI(TAG, "trace Fopen \"%s\" (AES rez %lu, change %lu, mode %04lx, video %04lx)", text,
                 (unsigned long)(arg2 >> 16), (unsigned long)(arg2 & 0xFFFF),
                 (unsigned long)(arg1 >> 16), (unsigned long)(arg1 & 0xFFFF));
        break;
    case 0x4E:
        ESP_LOGI(TAG, "trace Fsfirst \"%s\" (AES rez %lu, change %lu, mode %04lx, video %04lx)", text,
                 (unsigned long)(arg2 >> 16), (unsigned long)(arg2 & 0xFFFF),
                 (unsigned long)(arg1 >> 16), (unsigned long)(arg1 & 0xFFFF));
        break;
    case 0x3F: {
        // The data is the frame of the call: buffer address at byte 14
        uint32_t buf = ((uint32_t)w[7] << 16) | w[8];
        set_shared_var(SHARED_VARIABLE_TRACE_BUFFER, buf);
        ESP_LOGI(TAG, "trace Fread handle %lu, %lu bytes to %06lx", (unsigned long)(arg1 >> 16),
                 (unsigned long)((arg1 << 16) | (arg2 >> 16)), (unsigned long)buf);
        break;
    }
    case 0x3E:
        ESP_LOGI(TAG, "trace Fclose handle %lu, last buffer:", (unsigned long)(arg1 >> 16));
        for (unsigned i = 0; i < n; i += 100)
            ESP_LOGI(TAG, "  %.100s", text + i);
        break;
    default:
        ESP_LOGI(TAG, "trace call 0x%02x", opcode);
        break;
    }
}

static void debug_command(const hulk_packet_t *pkt)
{
    uint32_t addr = ((uint32_t)pkt->words[3] << 16) | pkt->words[2];   // d3, low word first
    unsigned bytes = pkt->size > 16 ? (pkt->size - 16) & ~1u : 0;
    if ((addr >> 16) == 0x5452) {
        log_trace(pkt, addr & 0xFF);
        return;
    }
    if ((addr >> 16) == 0x5243) {
        read_check_report(addr, ((uint32_t)pkt->words[5] << 16) | pkt->words[4]);
        return;
    }
    if ((addr >> 16) == 0x5354) {       // the deepest use of the hook stack so far
        static uint32_t s_stack_used;
        if ((addr & 0xFFFF) > s_stack_used || (addr & 0xFFFF) < s_stack_used / 2) {
            s_stack_used = addr & 0xFFFF;
            ESP_LOGI(TAG, "hook stack: %lu bytes used", (unsigned long)s_stack_used);
        }
        return;
    }
    if (addr == 0x380)
        log_crash_info(pkt);
    else
        tos_block(addr, pkt->words + 2 + 6, bytes);
}

// Bytes in the Atari's order (byte 0 at the even address) into the shadow's CPU word order
static void write_bytes(uint32_t offset, const uint8_t *data, size_t len)
{
    uint8_t *mem = (uint8_t *)shared() + offset;
    for (size_t i = 0; i < len; i++)
        mem[i ^ 1] = data[i];
}

// --- The network for the Atari ----------------------------------------------------

static uint32_t get16be(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t get32be(const uint8_t *p) { return get16be(p) << 16 | get16be(p + 2); }

// The payload of a network command as bytes: words after the token, high byte first
static uint32_t net_payload(const hulk_packet_t *pkt, uint8_t *b, uint32_t size)
{
    uint32_t n = pkt->size > 4 ? pkt->size - 4 : 0;
    if (n > size)
        n = size;
    for (uint32_t i = 0; i < n; i++)
        b[i] = i & 1 ? pkt->words[2 + i / 2] & 0xFF : pkt->words[2 + i / 2] >> 8;
    return n;
}

static void net_status(uintptr_t m, uint32_t status)
{
    WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_NET_STATUS, status);
    shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_NET_STATUS, 4);
}

// The word CART_NET.STX polls: frames waiting, without a command
static bool net_pending_publish(uintptr_t m)
{
    uint8_t b[2];
    uint32_t n = net_bridge_pending();
    b[0] = n >> 8;
    b[1] = n;
    uint8_t *mem = (uint8_t *)m + GEMDRVEMUL_NET_PENDING;
    if (mem[1] == b[0] && mem[0] == b[1])       // stored like write_bytes: bytes swapped
        return false;
    write_bytes(GEMDRVEMUL_NET_PENDING, b, 2);
    shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_NET_PENDING, 2);
    // The /ROM4 copy at once: marking it would make the next sync compare all the
    // blocks between it and /ROM3
    uint8_t *rom4 = (uint8_t *)shadow_base() + GEMDRVEMUL_NET_PENDING_ROM4;
    rom4[0] = b[1];                     // CPU order, like the rest of the shadow
    rom4[1] = b[0];
    shadow_write_range(GEMDRVEMUL_NET_PENDING_ROM4, 2);
    return true;
}

// Dfree and Dgetpath give the GEMDOS drive number, the others the slot
static int slot_of_drive(uint16_t drive)
{
    for (int i = 0; i < s_slot_count; i++)
        if (s_slot_drive[i] == drive)
            return i;
    return -1;
}

// A string field of a command: high byte first, always zero-terminated
static void payload_field(const uint16_t *w, char *out, size_t len)
{
    for (size_t i = 0; i < len; i += 2) {
        out[i] = w[i / 2] >> 8;
        out[i + 1] = w[i / 2] & 0xFF;
    }
    out[len - 1] = 0;
}

static void write_field(uint32_t offset, const char *text, size_t len)
{
    char field[128];
    memset(field, 0, sizeof(field));
    strncpy(field, text, len - 1);
    write_bytes(offset, (const uint8_t *)field, len);
}

static uint8_t to_bcd(int v)
{
    return ((v / 10) << 4) | (v % 10);
}

// The clock for GEMDRIVE: the IKBD message to set the keyboard clock and the DOS date/time.
// The bytes as rtcemul.c of SideTNFS writes them.
static void write_datetime(const struct tm *t)
{
    uintptr_t m = shared();
    volatile uint8_t *b = (volatile uint8_t *)(m + GEMDRVEMUL_RTC_DATETIME_BCD);
    int year = t->tm_year + 1900;
    b[1] = 0x1B;
    b[0] = to_bcd((s_y2k_patch ? year - 30 : year) % 100);
    b[3] = to_bcd(t->tm_mon + 1);
    b[2] = to_bcd(t->tm_mday);
    b[5] = to_bcd(t->tm_hour);
    b[4] = to_bcd(t->tm_min);
    b[7] = to_bcd(t->tm_sec);
    b[6] = 0;
    uint32_t date = ((year - 1980) << 9) | ((t->tm_mon + 1) << 5) | t->tm_mday;
    uint32_t tod = (t->tm_hour << 11) | (t->tm_min << 5) | (t->tm_sec / 2);
    WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_RTC_DATETIME_MSDOS, (date << 16) | tod);
}

static uint32_t status_word(wifi_state_t state)
{
    return state == WIFI_STATE_READY ? GEMDRV_STATUS_READY :
           state == WIFI_STATE_FAILED ? GEMDRV_STATUS_FAILED : GEMDRV_STATUS_BUSY;
}

// What GEMDRIVE looks at when it starts, and the floppy emulator's word for the wait code:
// on the stack without GEMDRIVE (floppy.s)
static bool floppy_policy(void)
{
    uintptr_t m = shared();
    bool off = settings_cart_off(), floppy = floppy_emulator_on() && !off;
    uint16_t gem = !off && (!floppy || floppy_keep_drives());
#ifdef HULK_GEMDRIVE_OFF
    gem = 0;
#endif
    uint32_t buffer = floppy && !gem ? (s_cpu_cache ? 2 : 1) : 0;
    uint16_t drive = floppy_drive();
    volatile uint16_t *w_gem = (volatile uint16_t *)(m + GEMDRVEMUL_FLOPPY_SESSION_INSTALL_GEMDRIVE);
    volatile uint16_t *w_floppy = (volatile uint16_t *)(m + GEMDRVEMUL_FLOPPY_SESSION_INSTALL_FLOPPY);
    volatile uint16_t *w_drive = (volatile uint16_t *)(m + GEMDRVEMUL_FLOPPY_SESSION_DRIVE_NUMBER);
    volatile uint16_t *w_buffer = (volatile uint16_t *)(m + GEMDRVEMUL_SHARED_VARIABLES + SHARED_VARIABLE_BUFFER_TYPE * 4 + 2);
    bool changed = *w_gem != gem || *w_floppy != floppy || *w_drive != drive;
    if (changed) {
        *w_gem = gem;
        *w_floppy = floppy;
        *w_drive = drive;
        shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_FLOPPY_SESSION_INSTALL_GEMDRIVE, 6);
    }
    if (*w_buffer != buffer) {
        set_shared_var(SHARED_VARIABLE_BUFFER_TYPE, buffer);
        changed = true;                 // in the status area: no mark needed
    }
    return changed;
}

// The image in use for the Atari: geometry, BPB, and "changed" so that TOS reads it anew
static void floppy_publish(void)
{
    uintptr_t m = shared();
    const floppy_image_t *f = floppy_image();
    WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FLOPPY_SESSION_STATUS, f ? 0 : 1);
    if (f) {
        WRITE_WORD(m, GEMDRVEMUL_FLOPPY_SESSION_SIDES, f->sides);
        WRITE_WORD(m, GEMDRVEMUL_FLOPPY_SESSION_SECTORS_PER_TRACK, f->sectors_per_track);
        WRITE_WORD(m, GEMDRVEMUL_FLOPPY_SESSION_TRACKS, f->tracks);
        WRITE_WORD(m, GEMDRVEMUL_FLOPPY_SESSION_BYTES_PER_SECTOR, 512);
        for (int i = 0; i < 9; i++)
            WRITE_WORD(m, GEMDRVEMUL_FLOPPY_SESSION_BPB + i * 2, f->bpb[i]);
    }
    WRITE_WORD(m, GEMDRVEMUL_FLOPPY_SESSION_MEDIA_CHANGED, f ? 1 : 0);
    shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_FLOPPY_SESSION_STATUS,
                GEMDRVEMUL_FLOPPY_SESSION_END - GEMDRVEMUL_FLOPPY_SESSION_STATUS);
}

bool gemdrv_floppy_installed(void)
{
    return s_floppy_hooks;
}

bool gemdrv_poll(void)
{
    uintptr_t m = shared();
    volatile uint32_t *net = (volatile uint32_t *)(m + GEMDRVEMUL_NETWORK_STATUS);
    volatile uint32_t *rtc = (volatile uint32_t *)(m + GEMDRVEMUL_RTC_STATUS);
    bool changed = false;
    uint32_t v = status_word(wifi_link_state());
    if (*net != v) {
        *net = v;
        changed = true;
    }
    struct tm t;
    static int s_last_sec = -1;
    if (wifi_local_time(&t) && t.tm_sec != s_last_sec) {
        s_last_sec = t.tm_sec;
        write_datetime(&t);
        changed = true;
    }
    // Button 1, the console or the web page: GEMDRIVE reads this when it starts, after the
    // next reset
    if (floppy_policy())
        changed = true;
    if (floppy_take_change()) {
        floppy_publish();
        changed = true;
    }
    status_led_emulator(floppy_emulator_on());
    if (net_pending_publish(m))
        changed = true;
    v = status_word(wifi_time_state());     // after the time it announces
    if (*rtc != v) {
        *rtc = v;
        changed = true;
    }
    return changed;
}

// The drive table from the settings: at the start of the cartridge and again when GEMDRIVE
// starts (SVERSION), so a change made meanwhile (web page) counts from the next reset
static void load_drives(void)
{
    // The drives from the settings, then the flash drive
    int slots = 0;
    for (int i = 0; i < SETTINGS_MAX_DRIVES; i++) {
        const settings_drive_t *d = settings_drive(i);
        if (d->state != SETTINGS_DRIVE_ENABLED)
            continue;
        if (d->type == SETTINGS_TYPE_TNFS) {
            if (d->transport != 0)
                ESP_LOGW(TAG, "drive %c: TCP is not there yet, using UDP", d->letter);
            fs_set_tnfs_slot(slots, d->host, d->port, d->mount_path);
        } else {
            fs_set_sd_slot(slots, d->sd_path);
        }
        s_slot_drive[slots++] = d->letter - 'A';
    }
    fs_set_flash_slot(slots);
    s_slot_drive[slots++] = settings_flash_letter() - 'A';
    s_slot_count = slots;
    const uint32_t drive_number = s_slot_drive[0];
    set_shared_var(SHARED_VARIABLE_FIRST_FILE_DESCRIPTOR, FIRST_FILE_DESCRIPTOR);
    set_shared_var(SHARED_VARIABLE_DRIVE_LETTER, 'A' + drive_number);
    set_shared_var(SHARED_VARIABLE_DRIVE_NUMBER, drive_number);
    set_shared_var(SHARED_VARIABLE_DRIVE_COUNT, slots);
    for (int i = 0; i < GEMDRIVE_MAX_RUNTIME_DRIVES; i++)
        set_shared_var(SHARED_VARIABLE_DRIVE_NUMBER_TABLE + i, i < slots ? s_slot_drive[i] : 0xFFFFFFFF);
}

void gemdrv_init(void)
{
    uintptr_t m = shared();

    // The network and the clock, see gemdrv_poll
    *((volatile uint32_t *)(m + GEMDRVEMUL_RTC_STATUS)) = GEMDRV_STATUS_BUSY;
    *((volatile uint32_t *)(m + GEMDRVEMUL_NETWORK_STATUS)) = GEMDRV_STATUS_BUSY;
    // The clock only when there is a network to get it from: GEMDRIVE waits for it
    *((volatile uint32_t *)(m + GEMDRVEMUL_RTC_ENABLED)) =
        settings_rtc()->enabled && settings_net()->ssid[0] ? 0xFFFFFFFF : 0;
    *((volatile uint16_t *)(m + GEMDRVEMUL_RTC_XBIOS_REENTRY_TRAP)) = 0;
    *((volatile uint32_t *)(m + GEMDRVEMUL_RTC_Y2K_PATCH)) = 0;
    *((volatile uint16_t *)(m + GEMDRVEMUL_PING_STATUS)) = 0;
    WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_TIMEOUT_SEC, 45);

    // GEMDRIVE and the floppy emulator, what the web page chose
    s_floppy_hooks = false;
    s_cpu_cache = false;
    floppy_boot();
    floppy_take_change();
    floppy_policy();
    floppy_publish();

    load_drives();
    set_shared_var(SHARED_VARIABLE_FAKE_FLOPPY, 0);
    set_shared_var(SHARED_VARIABLE_PROTOCOL_VERSION, GEMDOS_SLOT_PROTOCOL_VERSION);
    // Keep booting from the Atari's own drive (later a setting)
    set_shared_var(SHARED_VARIABLE_SET_CURRENT_DRIVE, 0);
    set_shared_var(SHARED_VARIABLE_NO_INSTALL, HULK_GEMDRIVE_NO_INSTALL);
    set_shared_var(SHARED_VARIABLE_CODE_BUFFER, 0);
    set_shared_var(SHARED_VARIABLE_HOOK_STACK, 0);
    set_shared_var(SHARED_VARIABLE_READ_CHECK, 0);
    s_rc_on = false;
    set_shared_var(SHARED_VARIABLE_RAM_SEND, 0);
    set_shared_var(SHARED_VARIABLE_RAM_SEND_WRITE, 0);
    set_shared_var(SHARED_VARIABLE_RAM_FREAD_COPY, 0);
    set_shared_var(SHARED_VARIABLE_TRACE_BUFFER, 0);
    set_shared_var(SHARED_VARIABLE_DUMP_TOS, 0);              // set once the TOS version is known
    // GEMDRIVE polls the token this many times before a command times out: about
    // 5 s on an 8 MHz 68000. A 68030 polls about 4x faster, see SVERSION below.
    set_shared_var(SHARED_VARIABLE_SYNC_TIMEOUT, SYNC_TIMEOUT_68000);

    write_string(GEMDRVEMUL_DEFAULT_PATH, "", 128);
    fs_reset();

    *((volatile uint32_t *)(m + GEMDRVEMUL_RANDOM_TOKEN_SEED)) = esp_random();
}

void gemdrv_command(const hulk_packet_t *pkt)
{
    uintptr_t m = shared();
    // The first two payload words are the token (d2), the parameters follow
    random_token = pkt->words[1] | ((uint32_t)pkt->words[0] << 16);
    const uint16_t *payloadPtr = pkt->words + 2;
#if HULK_GEMDRIVE_NO_INSTALL
    static unsigned s_seq;
    ++s_seq;
    if ((pkt->cmd & 0xFFF0) != 0x0620)      // the network: too many
        ESP_LOGI(TAG, "#%u cmd %04x, %u bytes, token %08lx", s_seq, pkt->cmd, pkt->size, (unsigned long)random_token);
#endif

    switch (pkt->cmd) {
    case GEMDRVEMUL_PING:
        *((volatile uint16_t *)(m + GEMDRVEMUL_PING_STATUS)) = 0x1;
        ESP_LOGI(TAG, "PING");
        break;

    case GEMDRVEMUL_SAVE_VECTORS: {
        uint32_t trap_old = ((uint32_t)payloadPtr[0] << 16) | payloadPtr[1];
        uint32_t xbra = ((uint32_t)payloadPtr[3] << 16) | payloadPtr[2];
        // Self-modifying cartridge code: the XBRA structure in the ROM4 image
        if (xbra >= ATARI_ROM4_START && xbra + 4 <= ATARI_ROM4_START + SHADOW_ROM3) {
            uintptr_t code = shadow_base() + xbra - ATARI_ROM4_START;
            *((volatile uint16_t *)code) = trap_old & 0xFFFF;
            *((volatile uint16_t *)(code + 2)) = trap_old >> 16;
            shadow_mark(xbra - ATARI_ROM4_START, 4);
        }
        ESP_LOGI(TAG, "SAVE_VECTORS: GEMDOS trap %08lx, XBRA at %06lx",
                 (unsigned long)trap_old, (unsigned long)xbra);
        break;
    }

    case GEMDRVEMUL_SAVE_XBIOS_VECTOR: {
        uint32_t old = ((uint32_t)payloadPtr[0] << 16) | payloadPtr[1];
        *((volatile uint16_t *)(m + GEMDRVEMUL_OLD_XBIOS_TRAP)) = old & 0xFFFF;
        *((volatile uint16_t *)(m + GEMDRVEMUL_OLD_XBIOS_TRAP + 2)) = old >> 16;
        ESP_LOGI(TAG, "SAVE_XBIOS_VECTOR: %08lx", (unsigned long)old);
        break;
    }

    case GEMDRVEMUL_REENTRY_LOCK:
        *((volatile uint16_t *)(m + GEMDRVEMUL_REENTRY_TRAP)) = 0xFFFF;
        break;
    case GEMDRVEMUL_REENTRY_UNLOCK:
        *((volatile uint16_t *)(m + GEMDRVEMUL_REENTRY_TRAP)) = 0;
        break;
    case GEMDRVEMUL_REENTRY_XBIOS_LOCK:
        *((volatile uint16_t *)(m + GEMDRVEMUL_RTC_XBIOS_REENTRY_TRAP)) = 0xFFFF;
        break;
    case GEMDRVEMUL_REENTRY_XBIOS_UNLOCK:
        *((volatile uint16_t *)(m + GEMDRVEMUL_RTC_XBIOS_REENTRY_TRAP)) = 0;
        break;

    case GEMDRVEMUL_SET_SHARED_VAR: {
        uint32_t index = ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0];   // d3
        uint32_t value = ((uint32_t)payloadPtr[3] << 16) | payloadPtr[2];   // d4
        set_shared_var(index, value);
        ESP_LOGI(TAG, "SET_SHARED_VAR %lu = %08lx", (unsigned long)index, (unsigned long)value);
        // First command of a boot, also after a warm reset (no gemdrv_init then): the
        // addresses of GEMDRIVE's wait code RAM and hook stack are from the previous boot
        if (index == SHARED_VARIABLE_SVERSION) {
            set_shared_var(SHARED_VARIABLE_CODE_BUFFER, 0);
            set_shared_var(SHARED_VARIABLE_HOOK_STACK, 0);
            set_shared_var(SHARED_VARIABLE_RAM_SEND, 0);
            set_shared_var(SHARED_VARIABLE_RAM_SEND_WRITE, 0);
            set_shared_var(SHARED_VARIABLE_RAM_FREAD_COPY, 0);
            s_floppy_hooks = false;
            net_bridge_set(0, 0);       // STinG is gone with the reset
            fs_reset();
            load_drives();
            // The keyboard clock of TOS 1 cannot hold a year after 1999. GEMDRIVE then
            // sets a year 30 back and corrects XBIOS Gettime. A low word with the high
            // bit set is EmuTOS, which handles this itself; TOS 2 and up have no need.
            s_y2k_patch = (value >> 16) < 0x0200 && !(value & 0x8000);
            WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_RTC_Y2K_PATCH, s_y2k_patch ? 0xFFFFFFFF : 0);
        }
        // A TT or Falcon (_MCH): the wait code on the stack needs a flush of the cache
        if (index == SHARED_VARIABLE_HARDWARE_TYPE)
            s_cpu_cache = (value >> 16) >= 2;
        // TOS 4: the Falcon can read a wrong word from the cartridge now and then
        if (index == SHARED_VARIABLE_SVERSION && (value >> 24) == 0x04) {
            set_shared_var(SHARED_VARIABLE_READ_CHECK, 1);
            s_rc_on = true;
        }
        // TOS 3 and 4: a TT or Falcon with a 68030
        if (index == SHARED_VARIABLE_SVERSION && (value >> 16) >= 0x0300)
            set_shared_var(SHARED_VARIABLE_SYNC_TIMEOUT, SYNC_TIMEOUT_68030);
        // Only TOS 4 (Falcon) has its ROM at $E00000-$E7FFFF
        if (TOS_DUMP && index == SHARED_VARIABLE_SVERSION && (value >> 16) >= 0x0400 && !s_tos_done)
            set_shared_var(SHARED_VARIABLE_DUMP_TOS, 1);
        break;
    }

    // --- The floppy emulator (atari/gemdrive/src/inc/floppy.s) ------------------------
    case GEMDRVEMUL_FLOPPY_SAVE_VECTORS: {
        // main.c waited for the image: this answer decides whether the Atari boots from it
        if (floppy_take_change() || !s_floppy_hooks)
            floppy_publish();
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FLOPPY_SESSION_OLD_HDV_BPB, ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0]);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FLOPPY_SESSION_OLD_HDV_RW, ((uint32_t)payloadPtr[3] << 16) | payloadPtr[2]);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FLOPPY_SESSION_OLD_HDV_MEDIACH, ((uint32_t)payloadPtr[5] << 16) | payloadPtr[4]);
        shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_FLOPPY_SESSION_OLD_HDV_BPB, 12);
        s_floppy_hooks = true;
        ESP_LOGI(TAG, "floppy hooks installed, image %s", floppy_image() ? floppy_active_name() : "none");
        break;
    }
    case GEMDRVEMUL_FLOPPY_SAVE_XBIOS_VECTOR:
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FLOPPY_SESSION_OLD_XBIOS_VECTOR, ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0]);
        shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_FLOPPY_SESSION_OLD_XBIOS_VECTOR, 4);
        break;
    case GEMDRVEMUL_FLOPPY_READ_SECTOR: {
        uint32_t lba = ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0];
        const uint8_t *data = floppy_sector(lba);
        if (data) {
            uint16_t chk = 0;
            for (int i = 0; i < 512; i += 2)
                chk += (data[i] << 8) | data[i + 1];
            read_chk_publish(chk, 512);
            write_bytes(GEMDRVEMUL_FLOPPY_SESSION_SECTOR_DATA, data, 512);
            shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_FLOPPY_SESSION_SECTOR_DATA, 512);
            status_led_activity();
        } else {
            ESP_LOGW(TAG, "floppy sector %lu does not exist", (unsigned long)lba);
        }
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FLOPPY_SESSION_STATUS, data ? 0 : 1);
        shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_FLOPPY_SESSION_STATUS, 4);
        break;
    }
    case GEMDRVEMUL_FLOPPY_MEDIA_CHANGE_ACK:
        WRITE_WORD(m, GEMDRVEMUL_FLOPPY_SESSION_MEDIA_CHANGED, 0);
        shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_FLOPPY_SESSION_MEDIA_CHANGED, 2);
        break;

    // --- The drive: folder HD of the microSD card (gemdrv_fs.c) -----------
    case GEMDRVEMUL_FSFIRST_CALL: {
        char path[192];
        uint8_t dta_out[FS_DTA_SIZE];
        uint32_t dta = ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0];
        payload_string(pkt, path, sizeof(path));
        int16_t r = fs_fsfirst(payloadPtr[3], dta, path, payloadPtr[2], dta_out);
        fs_mark_dta(dta_out);
        write_bytes(GEMDRVEMUL_DTA_TRANSFER, dta_out, FS_DTA_SIZE);
        WRITE_WORD(m, GEMDRVEMUL_DTA_F_FOUND, (uint16_t)r);
        ESP_LOGI(TAG, "Fsfirst \"%s\" (slot %u, attr %02x, DTA %06lx): %d", path, payloadPtr[3],
                 payloadPtr[2], (unsigned long)dta, r);
        break;
    }
    case GEMDRVEMUL_FSNEXT_CALL: {
        uint8_t dta_out[FS_DTA_SIZE];
        uint32_t dta = ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0];
        int16_t r = fs_fsnext(dta, dta_out);
        fs_mark_dta(dta_out);
        write_bytes(GEMDRVEMUL_DTA_TRANSFER, dta_out, FS_DTA_SIZE);
        WRITE_WORD(m, GEMDRVEMUL_DTA_F_FOUND, (uint16_t)r);
        break;
    }
    case GEMDRVEMUL_PTERM_CALL: {
        uint32_t bp = ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0];
        int n = fs_pterm(bp);
        if (n)
            ESP_LOGI(TAG, "process %06lx ended: %d file(s) left open, closed", (unsigned long)bp, n);
        break;
    }
    case GEMDRVEMUL_DTA_EXIST_CALL: {
        uint32_t dta = ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0];
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_DTA_EXIST, fs_dta_exists(dta) ? dta : 0);
        break;
    }
    case GEMDRVEMUL_DTA_RELEASE_CALL: {
        uint32_t dta = ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0];
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_DTA_RELEASE, fs_dta_release(dta) ? 1 : 0);
        break;
    }

    case GEMDRVEMUL_FOPEN_CALL: {
        char path[256];
        payload_string(pkt, path, sizeof(path));
        fs_set_owner(((uint32_t)payloadPtr[5] << 16) | payloadPtr[4]);
        int32_t r = fs_fopen(payloadPtr[2], path, payloadPtr[0]);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FOPEN_HANDLE, (uint32_t)r);
        ESP_LOGI(TAG, "Fopen \"%s\": %ld", path, (long)r);
        break;
    }
    case GEMDRVEMUL_READ_BUFF_CALL: {
        // Handle in d3, the bytes still to read in d5; one buffer per command
        static uint8_t buf[GEMDRVEMUL_READ_BUFF_SIZE];
        uint32_t pending = ((uint32_t)payloadPtr[5] << 16) | payloadPtr[4];
        int32_t n = fs_fread(payloadPtr[0], buf, pending > sizeof(buf) ? sizeof(buf) : pending);
        if (n < 0)
            ESP_LOGW(TAG, "Fread %ld: d3 %04x %04x d4 %04x %04x d5 %04x %04x", (long)n, payloadPtr[1],
                     payloadPtr[0], payloadPtr[3], payloadPtr[2], payloadPtr[5], payloadPtr[4]);
        if (n > 0) {
            uint16_t chk = 0;
            for (int32_t i = 0; i < n; i += 2)
                chk += (buf[i] << 8) | (i + 1 < n ? buf[i + 1] : 0);
            read_chk_publish(chk, n);
            write_bytes(GEMDRVEMUL_READ_BUFF, buf, n);
            shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_READ_BUFF, n);
        }
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_READ_BYTES, (uint32_t)n);
        break;
    }
    case GEMDRVEMUL_FCLOSE_CALL:
        WRITE_WORD(m, GEMDRVEMUL_FCLOSE_STATUS, (uint16_t)fs_fclose(payloadPtr[0]));
        break;
    case GEMDRVEMUL_FSEEK_CALL: {
        int32_t offset = (int32_t)(((uint32_t)payloadPtr[3] << 16) | payloadPtr[2]);
        int32_t r = fs_fseek(payloadPtr[0], offset, payloadPtr[4]);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FSEEK_STATUS, (uint32_t)r);
        break;
    }
    case GEMDRVEMUL_FDATETIME_CALL: {
        // Flag in d3 (non-zero: set the date), handle in d4, in d5 the date and time to set.
        uint16_t time = payloadPtr[5], date = payloadPtr[4];
        int32_t r = payloadPtr[0] ? fs_fdatime_set(payloadPtr[2], time, date)
                                  : fs_fdatime(payloadPtr[2], &time, &date);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FDATETIME_TIME, time);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FDATETIME_DATE, date);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FDATETIME_STATUS, (uint32_t)r);
        break;
    }
    case GEMDRVEMUL_FATTRIB_CALL: {
        char path[128];
        payload_string(pkt, path, sizeof(path));
        int32_t r = fs_fattrib(payloadPtr[4], path, payloadPtr[0], payloadPtr[2]);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FATTRIB_STATUS, (uint32_t)r);
        ESP_LOGI(TAG, "Fattrib \"%s\" (slot %u, flag %u): %ld", path, payloadPtr[4], payloadPtr[0], (long)r);
        break;
    }
    case GEMDRVEMUL_SAVE_BASEPAGE:
        memcpy((void *)(m + GEMDRVEMUL_EXEC_PD), payloadPtr + 6, 256);
        break;
    case GEMDRVEMUL_SAVE_EXEC_HEADER:
        memcpy((void *)(m + GEMDRVEMUL_EXEC_HEADER), payloadPtr + 6, 28);
        break;

    case GEMDRVEMUL_PEXEC_CALL: {
        uint16_t mode = payloadPtr[0];
        uint32_t stack = ((uint32_t)payloadPtr[3] << 16) | payloadPtr[2];
        uint32_t fname = ((uint32_t)payloadPtr[5] << 16) | payloadPtr[4];
        uint32_t cmdline = ((uint32_t)payloadPtr[7] << 16) | payloadPtr[6];
        uint32_t envstr = ((uint32_t)payloadPtr[9] << 16) | payloadPtr[8];
        *((volatile uint16_t *)(m + GEMDRVEMUL_PEXEC_MODE)) = mode;
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_PEXEC_STACK_ADDR, stack);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_PEXEC_FNAME, fname);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_PEXEC_CMDLINE, cmdline);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_PEXEC_ENVSTR, envstr);
        ESP_LOGI(TAG, "Pexec mode %u", mode);
        break;
    }

    case GEMDRVEMUL_DGETPATH_CALL:
        // d3: the GEMDOS drive number, not the slot
        write_string(GEMDRVEMUL_DEFAULT_PATH,
                     fs_dgetpath(slot_of_drive(payloadPtr[0])), 128);
        break;
    case GEMDRVEMUL_DSETPATH_CALL: {
        char path[256];
        payload_string(pkt, path, sizeof(path));
        int16_t r = fs_dsetpath(payloadPtr[0], path);
        WRITE_WORD(m, GEMDRVEMUL_SET_DPATH_STATUS, (uint16_t)r);
        ESP_LOGI(TAG, "Dsetpath \"%s\" (slot %u): %d", path, payloadPtr[0], r);
        break;
    }
    case GEMDRVEMUL_DFREE_CALL:
        // Free clusters, total clusters, bytes per sector, sectors per cluster
    {
        uint32_t free_clusters = fs_free_clusters(slot_of_drive(payloadPtr[0]));
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_DFREE_STRUCT, free_clusters);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_DFREE_STRUCT + 4, free_clusters > 65535 ? free_clusters : 65535);
    }
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_DFREE_STRUCT + 8, 512);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_DFREE_STRUCT + 12, 2);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_DFREE_STATUS, 0);
        break;

    // --- What changes a drive: TNFS only, the rest answers EACCDN (gemdrv_fs.c) --------
    case GEMDRVEMUL_FCREATE_CALL: {
        char path[256];
        payload_string(pkt, path, sizeof(path));
        fs_set_owner(((uint32_t)payloadPtr[5] << 16) | payloadPtr[4]);
        int32_t r = fs_fcreate(payloadPtr[2], path, payloadPtr[0]);
        WRITE_WORD(m, GEMDRVEMUL_FCREATE_HANDLE, (uint16_t)r);
        ESP_LOGI(TAG, "Fcreate \"%s\": %ld", path, (long)r);
        break;
    }
    case GEMDRVEMUL_FDELETE_CALL: {
        char path[256];
        payload_string(pkt, path, sizeof(path));
        int16_t r = fs_fdelete(payloadPtr[0], path);
        WRITE_WORD(m, GEMDRVEMUL_FDELETE_STATUS, (uint16_t)r);
        ESP_LOGI(TAG, "Fdelete \"%s\": %d", path, r);
        break;
    }
    case GEMDRVEMUL_DCREATE_CALL: {
        char path[256];
        payload_string(pkt, path, sizeof(path));
        int16_t r = fs_dcreate(payloadPtr[0], path);
        WRITE_WORD(m, GEMDRVEMUL_DCREATE_STATUS, (uint16_t)r);
        ESP_LOGI(TAG, "Dcreate \"%s\" (slot %u): %d", path, payloadPtr[0], r);
        break;
    }
    case GEMDRVEMUL_DDELETE_CALL: {
        char path[256];
        payload_string(pkt, path, sizeof(path));
        WRITE_WORD(m, GEMDRVEMUL_DDELETE_STATUS, (uint16_t)fs_ddelete(payloadPtr[0], path));
        break;
    }
    case GEMDRVEMUL_FRENAME_CALL: {
        // Slots in d3 and d4; both paths in 128 bytes each
        char from[128], to[128];
        payload_field(payloadPtr + 6, from, sizeof(from));
        payload_field(payloadPtr + 6 + 64, to, sizeof(to));
        int32_t r = fs_frename(payloadPtr[0], payloadPtr[2], from, to);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_FRENAME_STATUS, (uint32_t)r);
        break;
    }
    case GEMDRVEMUL_WRITE_BUFF_CALL: {
        // Handle in d3, the bytes still to write in d5, then always 2 KB of data. GEMDRIVE
        // sends again when the checksum (a sum of the words of the whole block) differs,
        // and moves on with WRITE_BUFF_CHECK.
        static uint8_t buf[GEMDRVEMUL_WRITE_BUFF_SIZE];
        const uint16_t *w = payloadPtr + 6;
        uint32_t pending = ((uint32_t)payloadPtr[5] << 16) | payloadPtr[4];
        uint32_t len = pending > sizeof(buf) ? sizeof(buf) : pending;
        uint16_t chk = 0;
        for (size_t i = 0; i < sizeof(buf) / 2; i++) {
            buf[2 * i] = w[i] >> 8;
            buf[2 * i + 1] = w[i] & 0xFF;
            chk += w[i];
        }
        {   // Diagnostics: a block sent again (its sum differed: no WRITE_BUFF_CHECK came after
            // the try before it) is compared with that try, to see what the bus changed
            static uint16_t prev[GEMDRVEMUL_WRITE_BUFF_SIZE / 2];
            static uint16_t prev_handle = 0xFFFF;
            static uint32_t prev_pending, resends, blocks;
            blocks++;
            if (s_wr_unconfirmed && payloadPtr[0] == prev_handle && pending == prev_pending) {
                int diffs = 0;
                char line[160];
                size_t o = 0;
                for (size_t i = 0; i < sizeof(buf) / 2; i++) {
                    if (prev[i] == w[i])
                        continue;
                    if (diffs < 6 && o < sizeof(line) - 24)
                        o += snprintf(line + o, sizeof(line) - o, " [%u] %04x>%04x", (unsigned)i, prev[i], w[i]);
                    diffs++;
                }
                line[o] = 0;
                ESP_LOGW(TAG, "write block sent again (%lu of %lu blocks), %d words differ:%s",
                         (unsigned long)++resends, (unsigned long)blocks, diffs, line);
            }
            s_wr_unconfirmed = true;
            memcpy(prev, w, sizeof(prev));
            prev_handle = payloadPtr[0];
            prev_pending = pending;
        }
        int32_t n = fs_fwrite(payloadPtr[0], buf, len);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_WRITE_CHK, (uint32_t)chk);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_WRITE_BYTES, (uint32_t)n);
        break;
    }
    case GEMDRVEMUL_WRITE_BUFF_CHECK: {
        s_wr_unconfirmed = false;
        uint32_t len = ((uint32_t)payloadPtr[3] << 16) | payloadPtr[2];
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_WRITE_CONFIRM_STATUS,
                                (uint32_t)(int32_t)fs_fwrite_commit(payloadPtr[0], len));
        break;
    }

    // --- The configuration program (atari/config) ------------------------------------
    case GEMDRVEMUL_CONFIG_GET_INFO:
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_VERSION, CONFIG_PROTOCOL_VERSION);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_MAX_DRIVES, SETTINGS_MAX_DRIVES);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_DRIVE_COUNT, settings_drive_count());
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_DRIVE_LETTER, settings_flash_letter());
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_STATUS, SETTINGS_OK);
        break;
    case GEMDRVEMUL_CONFIG_GET_DRIVE: {
        uint32_t index = ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0];
        static const settings_drive_t none;
        const settings_drive_t *d = index < SETTINGS_MAX_DRIVES ? settings_drive(index) : &none;
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_DRV_STATUS,
                                index < SETTINGS_MAX_DRIVES ? SETTINGS_OK : SETTINGS_INVALID_INDEX);
        WRITE_WORD(m, GEMDRVEMUL_CONFIG_DRV_STATE, d->state);
        WRITE_WORD(m, GEMDRVEMUL_CONFIG_DRV_LETTER, d->letter);
        WRITE_WORD(m, GEMDRVEMUL_CONFIG_DRV_TYPE, d->type);
        WRITE_WORD(m, GEMDRVEMUL_CONFIG_DRV_TRANSPORT, d->transport);
        WRITE_WORD(m, GEMDRVEMUL_CONFIG_DRV_PORT, d->port);
        write_field(GEMDRVEMUL_CONFIG_DRV_NICKNAME, d->nickname, SETTINGS_NICK_LEN);
        write_field(GEMDRVEMUL_CONFIG_DRV_HOST, d->host, SETTINGS_HOST_LEN);
        write_field(GEMDRVEMUL_CONFIG_DRV_MOUNT, d->mount_path, SETTINGS_MOUNT_LEN);
        write_field(GEMDRVEMUL_CONFIG_DRV_SD_PATH, d->sd_path, SETTINGS_SD_PATH_LEN);
        break;
    }
    case GEMDRVEMUL_CONFIG_SET_DRIVE: {
        // Index (long), state, letter, type, transport, port, then the strings
        settings_drive_t d;
        uint32_t index = ((uint32_t)payloadPtr[1] << 16) | payloadPtr[0];
        const uint16_t *w = payloadPtr + 7;
        d.state = payloadPtr[2];
        d.letter = payloadPtr[3];
        d.type = payloadPtr[4];
        d.transport = payloadPtr[5];
        d.port = payloadPtr[6];
        payload_field(w, d.nickname, SETTINGS_NICK_LEN);
        w += SETTINGS_NICK_LEN / 2;
        payload_field(w, d.host, SETTINGS_HOST_LEN);
        w += SETTINGS_HOST_LEN / 2;
        payload_field(w, d.mount_path, SETTINGS_MOUNT_LEN);
        w += SETTINGS_MOUNT_LEN / 2;
        payload_field(w, d.sd_path, SETTINGS_SD_PATH_LEN);
        int r = settings_set_drive(index, &d);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_DRV_STATUS, r);
        ESP_LOGI(TAG, "set drive %lu: state %u, %c:, type %u, \"%.24s\" host \"%.64s\" mount \"%.32s\" sd \"%.64s\": %d",
                 (unsigned long)index, d.state, d.letter >= 'A' && d.letter <= 'Z' ? d.letter : '?', d.type,
                 d.nickname, d.host, d.mount_path, d.sd_path, r);
        break;
    }
    case GEMDRVEMUL_CONFIG_SD_FOLDER: {
        // Create (word, 0 or 1), then the SD path as in SET_DRIVE
        char path[SETTINGS_SD_PATH_LEN];
        payload_field(payloadPtr + 1, path, SETTINGS_SD_PATH_LEN);
        int r = fs_sd_folder(path, payloadPtr[0] != 0);
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_DRV_STATUS, r);
        ESP_LOGI(TAG, "SD folder \"%s\"%s: %d", path, payloadPtr[0] ? ", create" : "", r);
        break;
    }
    case GEMDRVEMUL_CONFIG_DELETE_DRIVE:
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_DRV_STATUS,
                                settings_delete_drive(((uint32_t)payloadPtr[1] << 16) | payloadPtr[0]));
        break;
    case GEMDRVEMUL_CONFIG_SET_CONFIG_DRIVE:
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_DRV_STATUS,
                                settings_set_flash_letter(((uint32_t)payloadPtr[1] << 16) | payloadPtr[0]));
        break;
    case GEMDRVEMUL_CONFIG_SAVE: {
        int r = settings_save();
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_DRV_STATUS, r);
        ESP_LOGI(TAG, "settings saved: %d", r);
        break;
    }
    case GEMDRVEMUL_CONFIG_GET_NETWORK: {
        const settings_net_t *n = settings_net();
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_NET_STATUS, SETTINGS_NET_OK);
        WRITE_WORD(m, GEMDRVEMUL_CONFIG_NET_AUTH, n->auth_mode);
        WRITE_WORD(m, GEMDRVEMUL_CONFIG_NET_DHCP, n->use_dhcp);
        write_field(GEMDRVEMUL_CONFIG_NET_SSID, n->ssid, sizeof(n->ssid));
        write_field(GEMDRVEMUL_CONFIG_NET_PASSWORD, n->password, sizeof(n->password));
        write_field(GEMDRVEMUL_CONFIG_NET_COUNTRY, n->country, sizeof(n->country));
        write_field(GEMDRVEMUL_CONFIG_NET_IP, n->ip_address, sizeof(n->ip_address));
        write_field(GEMDRVEMUL_CONFIG_NET_NETMASK, n->netmask, sizeof(n->netmask));
        write_field(GEMDRVEMUL_CONFIG_NET_GATEWAY, n->gateway, sizeof(n->gateway));
        write_field(GEMDRVEMUL_CONFIG_NET_DNS, n->primary_dns, sizeof(n->primary_dns));
        break;
    }
    case GEMDRVEMUL_CONFIG_SET_NETWORK: {
        settings_net_t n;
        const uint16_t *w = payloadPtr + 2;
        n.auth_mode = payloadPtr[0];
        n.use_dhcp = payloadPtr[1];
        payload_field(w, n.ssid, sizeof(n.ssid));
        w += sizeof(n.ssid) / 2;
        payload_field(w, n.password, sizeof(n.password));
        w += sizeof(n.password) / 2;
        payload_field(w, n.country, sizeof(n.country));
        w += sizeof(n.country) / 2;
        payload_field(w, n.ip_address, sizeof(n.ip_address));
        w += sizeof(n.ip_address) / 2;
        payload_field(w, n.netmask, sizeof(n.netmask));
        w += sizeof(n.netmask) / 2;
        payload_field(w, n.gateway, sizeof(n.gateway));
        w += sizeof(n.gateway) / 2;
        payload_field(w, n.primary_dns, sizeof(n.primary_dns));
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_NET_STATUS, settings_net_stage(&n));
        break;
    }
    case GEMDRVEMUL_CONFIG_SAVE_NETWORK:
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_NET_STATUS, settings_net_save());
        break;
    case GEMDRVEMUL_CONFIG_GET_RTC: {
        const settings_rtc_t *r = settings_rtc();
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_RTC_STATUS, SETTINGS_RTC_OK);
        WRITE_WORD(m, GEMDRVEMUL_CONFIG_RTC_ENABLED, r->enabled);
        write_field(GEMDRVEMUL_CONFIG_RTC_NTP, r->ntp_server, sizeof(r->ntp_server));
        write_field(GEMDRVEMUL_CONFIG_RTC_UTC, r->utc_offset, sizeof(r->utc_offset));
        break;
    }
    case GEMDRVEMUL_CONFIG_SET_RTC: {
        settings_rtc_t r;
        r.enabled = payloadPtr[0];
        payload_field(payloadPtr + 1, r.ntp_server, sizeof(r.ntp_server));
        payload_field(payloadPtr + 1 + sizeof(r.ntp_server) / 2, r.utc_offset, sizeof(r.utc_offset));
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_RTC_STATUS, settings_rtc_stage(&r));
        break;
    }
    case GEMDRVEMUL_CONFIG_SAVE_RTC:
        WRITE_AND_SWAP_LONGWORD(m, GEMDRVEMUL_CONFIG_RTC_STATUS, settings_rtc_save());
        break;
    case GEMDRVEMUL_CONFIG_RESTART:
        s_restart = true;       // after the answer, see gemdrv_restart_wanted
        break;

    case GEMDRVEMUL_DEBUG:
        debug_command(pkt);
        break;

    // --- The network for the Atari (CART_NET.STX, netbridge.c) -------------------------
    case GEMDRVEMUL_NET_INFO_CALL: {
        uint8_t info[GEMDRVEMUL_NET_INFO_SIZE];
        bool link = wifi_link_state() == WIFI_STATE_READY;
        net_bridge_info(info, link, !link && wifi_setup_active());
        write_bytes(GEMDRVEMUL_NET_INFO, info, sizeof(info));
        shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_NET_INFO, sizeof(info));
        net_status(m, 0);
        break;
    }
    case GEMDRVEMUL_NET_CTRL_CALL: {
        uint8_t b[16];
        net_payload(pkt, b, sizeof(b));
        uint32_t r = 1;                             // not for us
        if (!memcmp(b, "ATN", 4) && get16be(b + 4) == 1)
            r = get16be(b + 6) == 1 ? net_bridge_set(get32be(b + 8), get32be(b + 12))
                                    : get16be(b + 6) == 0 ? net_bridge_set(0, 0) : 2;
        net_status(m, r);
        break;
    }
    case GEMDRVEMUL_NET_TX_CALL: {
        static uint8_t b[GEMDRVEMUL_NET_HDR + NET_FRAME_MAX];
        uint32_t n = net_payload(pkt, b, sizeof(b)), len = get16be(b);
        net_status(m, len && GEMDRVEMUL_NET_HDR + len <= n ? net_bridge_tx(b + GEMDRVEMUL_NET_HDR, len) : 1);
        break;
    }
    case GEMDRVEMUL_NET_RX_CALL: {
        static uint8_t b[GEMDRVEMUL_NET_HDR + NET_FRAME_MAX];
        uint32_t pending, len = net_bridge_rx(b + GEMDRVEMUL_NET_HDR, NET_FRAME_MAX, &pending);
        memset(b, 0, GEMDRVEMUL_NET_HDR);
        b[0] = len >> 8;
        b[1] = len;
        b[2] = pending >> 8;
        b[3] = pending;
        write_bytes(GEMDRVEMUL_NET_RX, b, (GEMDRVEMUL_NET_HDR + len + 1) & ~1u);
        shadow_mark(SHADOW_ROM3 + GEMDRVEMUL_NET_RX, GEMDRVEMUL_NET_HDR + len + 1);
        net_pending_publish(m);
        net_status(m, 0);
        break;
    }

    case GEMDRVEMUL_CANCEL:
    case GEMDRVEMUL_SHOW_VECTOR_CALL:
    case GEMDRVEMUL_FSETDTA_CALL:
    case GEMDRVEMUL_DGETDRV_CALL:
    case GEMDRVEMUL_MALLOC_CALL:
    case GEMDRVEMUL_CONFIG_CHECK_UPDATE:
        break;

    default:
        // Not implemented yet: answer anyway, so the Atari does not wait for the timeout
        ESP_LOGW(TAG, "command 0x%04x (%u bytes) not implemented", pkt->cmd, pkt->size);
        break;
    }

    write_random_token();
    *((volatile uint32_t *)(m + GEMDRVEMUL_RANDOM_TOKEN_SEED)) = esp_random();
}

bool gemdrv_restart_wanted(void)
{
    return s_restart;
}

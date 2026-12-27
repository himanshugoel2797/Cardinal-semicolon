#include "serialio.h"
#include "debug_log.h"
#include "elf.h"
#include "boot_information.h"
#include "SysDebug/csmux.h"

#include "font.h"
//#include "wallpaper.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <cardinal/local_spinlock.h>

#define SERIAL_A ((uint16_t)0x3f8)
#define SERIAL_A_STATUS (SERIAL_A + 5)

#define SERIAL_B ((uint16_t)0x2f8)
#define SERIAL_B_STATUS (SERIAL_B + 5)

#define SET_BLACK_FG "\e[30m"
#define SET_RED_FG "\e[31m"
#define SET_WHITE_FG "\e[37m"
#define SET_GREEN_FG "\e[32m"

#define SET_BLACK_BG "\e[40m"
#define SET_RED_BG "\e[41m"
#define SET_WHITE_BG "\e[47m"
#define SET_GREEN_BG "\e[42m"

static uint32_t *fbuf = NULL;
static int stride;
static int char_pos = 0;
static int char_pos_limit = 0;
static int line = 0;
static int line_limit = 0;
static char *hex_str = "0123456789ABCDEF";
static char *dec_str = "0123456789";
static int g_debug_lock = 0;

int kernel_updatetraphandlers();

static inline bool serial_outputisready()
{
    uint8_t s = inb(SERIAL_A_STATUS);
    return (s & 0x20) != 0;
}

static inline bool serial_inputisready()
{
    uint8_t s = inb(SERIAL_A_STATUS);
    if (s == 0xFF)
        return false; // UART absent
    return (s & 0x1) != 0;
}

static inline void serial_output(char c)
{
    uint32_t spins = 0;
    while (serial_outputisready() == 0) {
        if (++spins >= 1000000u)
            return; // stuck/absent transmitter: drop rather than hang
        __asm__ volatile("pause");
    }
    outb(SERIAL_A, c);
}

static inline int serial_try_input(void)
{
    if (!serial_inputisready())
        return -1;
    return inb(SERIAL_A);
}

static inline char serial_input()
{
    for (;;) {
        int c = serial_try_input();
        if (c >= 0)
            return (char)c;
        __asm__ volatile("pause");
    }
}

static void render_char_locked(char c)
{
    if (fbuf == NULL || char_pos_limit <= 0 || line_limit <= 0)
        return;
    int x = 0;
    int y = 0;
    unsigned char uc = (unsigned char)c;
    if (uc >= 128)
        uc = '?';
    char *bitmap = font8x8_basic[uc];
    //memset(fbuf, 0xff, stride * 500);
    for (; x < 8; x++)
    {
        for (y = 0; y < 8; y++)
        {
            bool set = (uint8_t)bitmap[y] & (1 << x);
            fbuf[(y + line * 10) * stride / sizeof(uint32_t) + x + 8 * char_pos] = set ? 0xffffffff : 0x0;
        }
    }
    char_pos = (char_pos + 1) % char_pos_limit;
}

static void render_char(char c)
{
    int state = cli();
    local_spinlock_lock(&g_debug_lock);
    render_char_locked(c);
    local_spinlock_unlock(&g_debug_lock);
    sti(state);
}

int sysdebug_install_lfb()
{
    CardinalBootInfo *b_info = GetBootInfo();
    fbuf = NULL;
    stride = 0;
    char_pos_limit = 0;
    line_limit = 0;
    char_pos = 0;
    line = 0;

    if (b_info == NULL)
        return 0;
    uint64_t fb_addr = b_info->FramebufferAddress;
    uint32_t width = b_info->FramebufferWidth;
    uint32_t height = b_info->FramebufferHeight;
    uint32_t pitch = b_info->FramebufferPitch;
    if (fb_addr == 0 || fb_addr == ~0ULL || width < 8 || height < 10 ||
        pitch == 0 || (pitch % sizeof(uint32_t)) != 0 ||
        (uint64_t)pitch < (uint64_t)width * 4ull)
        return 0; // no usable framebuffer: leave fbuf disabled

    int cpl = (int)(width / 8);
    int ll = (int)(height / 10);
    if (cpl <= 0 || ll <= 0)
        return 0;

    fbuf = (uint32_t *)(fb_addr + 0xffff808000000000ULL);
    stride = (int)pitch;
    char_pos_limit = cpl;
    line_limit = ll;

    /*uint32_t *fbuf_ptr = fbuf;
    char *img_data = header_data;
    for (uint32_t y = 0; y < height; y++)
    {
        for (uint32_t x = 0; x < width; x++){
            if (x < b_info->FramebufferWidth && y < b_info->FramebufferHeight){
                uint8_t pixel[3];
                HEADER_PIXEL(img_data, pixel)
                fbuf_ptr[x] = ((uint32_t)pixel[0] << b_info->FramebufferRedFieldPosition) | ((uint32_t)pixel[1] << b_info->FramebufferGreenFieldPosition) | ((uint32_t)pixel[2] << b_info->FramebufferBlueFieldPosition);
            }
        }
        fbuf_ptr += stride / sizeof(uint32_t);
    }*/

        return 0;
}

void print_stream(void (*output_stream)(char) NONNULL,
                  const char *str NONNULL)
{
    if (output_stream == NULL || str == NULL)
        return;
    int state = cli();
    local_spinlock_lock(&g_debug_lock);
    while (*str != 0)
    {
        if (fbuf != NULL)
            render_char_locked(*str);
        output_stream(*(str++));
    }
    local_spinlock_unlock(&g_debug_lock);
    sti(state);
}

// Hook invoked at the top of debug_handle_trap (the PANIC path) before the
// interactive shell. SysTest installs one so a PANIC during a death test reports
// the death and resets instead of hanging in the shell; it returns normally when
// it decides not to act. NULL on a normal boot.
static void (*g_trap_hook)(void) = NULL;
void debug_set_trap_hook(void (*hook)(void)) { g_trap_hook = hook; }

static char priv_s[2048];
int WEAK debug_handle_trap()
{
    if (g_trap_hook != NULL)
        g_trap_hook(); // death-test path: may report + reset (never returns) when armed
    const char *p = priv_s;
    print_str(p);

    // In test mode a panic that is not an armed death test must fail the run
    // rather than hang forever in the interactive debug shell.
    CardinalBootInfo *bi = GetBootInfo();
    if (bi != NULL && strstr(bi->Cmdline, "cardinal.test") != NULL) {
        void (*exit_fn)(int) = (void (*)(int))elf_resolvefunction("test_platform_exit");
        if (exit_fn != NULL) {
            print_str("\r\n[debug] panic in test mode; exiting failure\r\n");
            exit_fn(1);
        }
    }

    debug_shell(serial_input, serial_output);
    return 0;
}
int WEAK print_str(const char *s)
{
    if (s == NULL)
        return -1;
    int state = cli();
    local_spinlock_lock(&g_debug_lock);
    //print_stream(serial_output, SET_RED_BG SET_WHITE_FG);
    log(s);
    if (fbuf != NULL)
        for (const char *r = s; *r != 0; r++)
            render_char_locked(*r);
    // Once CSMUX is active, the debug log rides CSMUX_CH_LOG over whatever the one
    // link is -- COM1 or a USB-serial adapter -- so a board whose only serial is a
    // USB-to-serial dongle still gets the log, alongside control (ch1) and GDB
    // (ch2), demuxed by the host. Before activation (or when CSMUX is off) it is
    // raw bytes on COM1, as on a normal boot. csmux_send / csmux_raw_write share
    // the TX lock so raw and framed output never interleave into a corrupt frame,
    // and csmux_send drops a frame re-entered from inside the transport write
    // (a log emitted mid-USB-transfer) rather than deadlocking.
    if (csmux_active())
        csmux_log_append(s, (uint32_t)strlen(s));
    else
        csmux_raw_write(s, (uint32_t)strlen(s));
    //print_stream(serial_output, SET_BLACK_BG SET_WHITE_FG);

    if (fbuf != NULL && line_limit > 0)
    {

        while (*s != 0)
        {

            if (*(s++) != '\n')
                continue;

            line = (line + 1) % line_limit;

            char_pos = 0;

            if (line == 0){
                memset(fbuf, 0, stride * line_limit * 10);
            }
        }

        //for(int i = 0; i < 50000000; i++)
        //    ;
    }

    local_spinlock_unlock(&g_debug_lock);
    sti(state);
    return 0;
}

void WEAK set_trap_str(const char *s)
{
    if (s == NULL) {
        priv_s[0] = '\0';
        return;
    }
    size_t n = strnlen(s, sizeof(priv_s) - 1);
    memcpy(priv_s, s, n);
    priv_s[n] = '\0';
}

int debug_shell(char (*input_stream)(), void (*output_stream)(char))
{

    if (input_stream == NULL)
        return -1;

    if (output_stream == NULL)
        return -1;

    // TODO: make load script be a platform specific file

    const int cmd_buf_len = 1024;
    char cmd_buf[cmd_buf_len];
    int cmd_buf_pos = 0;
    bool clear_buf = false;
    bool cmd_fnd = false;
    bool esc_pending = false;
    memset(cmd_buf, 0, cmd_buf_len);

    print_stream(output_stream,
                 "\r\n" SET_RED_FG
                 "PANIC detected. Entering debug mode.\r\n\r\n" SET_WHITE_FG ">");

    while (true)
    {
        char nchar;
        if (input_stream == serial_input) {
            // Non-blocking poll with a bounded idle timeout so an unattended
            // panic (or absent UART) does not hang the machine forever.
            uint64_t idle = 0;
            for (;;) {
                int c = serial_try_input();
                if (c >= 0) {
                    nchar = (char)c;
                    break;
                }
                if (++idle >= 200000000ull) {
                    print_stream(output_stream, "\r\n[debug shell timeout]\r\n");
                    return -1;
                }
                __asm__ volatile("pause");
            }
        } else {
            nchar = input_stream();
        }

        if (nchar == '\n')
            nchar = '\r';

        if (esc_pending) {
            esc_pending = false;
            if (nchar == 'x' || nchar == 'q' || nchar == '\e')
                return 0;
            continue; // swallow the rest of the escape sequence
        }
        if (nchar == '\e') {
            esc_pending = true;
            continue;
        }

        if (nchar == '\b') {
            if (cmd_buf_pos > 0) {
                cmd_buf[--cmd_buf_pos] = '\0';
                output_stream('\b');
                output_stream(' ');
                output_stream('\b');
            }
            continue;
        }

        if (nchar == '\r') {
            cmd_buf[cmd_buf_pos] = '\0';
            output_stream('\r');
            output_stream('\n');
            output_stream('\t');

            if (strncmp(cmd_buf, "call", 4) == 0 && cmd_buf[4] == ' ')
            {
                cmd_fnd = true;
                char *func_name = cmd_buf + 5;

                int (*f)() = (int (*)())elf_resolvefunction(func_name);
                if (f == NULL)
                    print_stream(output_stream, "Failed to find the function.\r\n");
                else
                {
                    int retVal = f();
                    (void)retVal;
                }
            }

            if (!cmd_fnd)
                print_stream(
                    output_stream,
                    "Unknown Command. Enter 'help' for a list of commands.\r\n");

            clear_buf = true;
        } else if (cmd_buf_pos < cmd_buf_len - 1) {
            cmd_buf[cmd_buf_pos++] = nchar;
            cmd_buf[cmd_buf_pos] = '\0';
            output_stream(nchar);
        }

        if (clear_buf)
        {
            memset(cmd_buf, 0, cmd_buf_len);
            clear_buf = false;
            cmd_fnd = false;
            cmd_buf_pos = 0;
            output_stream('>');
        }
    }

    return 0;
}

int init_serial_debug()
{
    kernel_updatetraphandlers();
    print_stream(
        serial_output, SET_GREEN_BG SET_RED_FG
        "\r\nKERNEL DEBUG SERVICES INITIALIZED\r\n" SET_WHITE_FG SET_BLACK_BG);
    return 0;
}

#define BASE_HEX 16

#define PRINT_BITCNT(bitcnt)                           \
    if (base == BASE_HEX)                             \
        for (int i = (bitcnt - 4); i >= 0; i -= 4)     \
        {                                              \
            serial_output(hex_str[(num >> i) & 0xF]);  \
        }

int WEAK print_int8(int8_t num, uint8_t base)
{
    PRINT_BITCNT(8)
    return 0;
}
int WEAK print_int16(int16_t num, uint8_t base) { PRINT_BITCNT(16) 
    return 0;}
int WEAK print_int32(int32_t num, uint8_t base) { PRINT_BITCNT(32) 
    return 0;}
int WEAK print_int64(int64_t num, uint8_t base) { PRINT_BITCNT(64) 
    return 0;}

int WEAK print_uint8(uint8_t num, uint8_t base) { PRINT_BITCNT(8) 
    return 0;}
int WEAK print_uint16(uint16_t num, uint8_t base) { PRINT_BITCNT(16) 
    return 0;}
int WEAK print_uint32(uint32_t num, uint8_t base) { PRINT_BITCNT(32) 
    return 0;}
int WEAK print_uint64(uint64_t num, uint8_t base) { PRINT_BITCNT(64) 
    return 0;}

void print_hexdump(void *datap, int len)
{
    uint8_t *data = (uint8_t *)datap;
    for (int off = 0; off < len; off += 16)
        for (int l_off = 0; l_off < 16 && off + l_off < len; l_off++)
        {
            if (l_off == 0)
            {
                print_uint64((uint64_t)&data[off + l_off], BASE_HEX);
                print_str("  ");
            }
            print_uint8(data[off + l_off], BASE_HEX);
            if (l_off == 7)
                print_str("  ");
            else if (l_off < 15)
                print_str(" ");
            else
                print_str("\r\n");
        }
    print_str("\r\n");
}
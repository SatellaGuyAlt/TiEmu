/*
 * QEMU emulation of a TiVo Series 1 DVR (starter machine skeleton)
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * Status: skeleton only.  It runs a boot PROM image from reset until the
 * firmware touches a device that is not modelled yet.  The memory map below
 * is a working assumption; see PLAN.md in the TiEmu repository.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "hw/boards.h"
#include "hw/loader.h"
#include "hw/ppc/ppc.h"
#include "hw/ppc/ppc4xx.h"
#include "sysemu/block-backend.h"
#include "sysemu/blockdev.h"
#include "sysemu/sysemu.h"
#include "chardev/char-fe.h"
#include "exec/cpu-common.h"
#include "hw/irq.h"
#include "qemu/timer.h"
#include "qemu/thread.h"
#include "cpu.h"
#include "hw/core/cpu.h"
#include "ui/console.h"
#include "sysemu/runstate.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

/* ------------------------------------------------------------------------- */
/* Board constants (all values are working assumptions; see PLAN.md)         */
/* ------------------------------------------------------------------------- */

/* 54 MHz on a standalone Series 1; DirecTV units run at 70-80 MHz. */
#define TIVO_S1_CPU_FREQ_HZ     (54 * 1000 * 1000)

/* Physical address of SDRAM.  16 MiB by default, 32 MiB on some units. */
#define TIVO_S1_RAM_BASE        0x00000000ULL
/* The PROM loads the kernel image at 0x80010000; mirror SDRAM there. */
#define TIVO_S1_ADDR_OFFSET     0x80000000ULL
#define TIVO_S1_RAM_ALIAS_BASE  TIVO_S1_ADDR_OFFSET

/* Boot PROM: 1 Mbit part (SST39VF010 or similar), mapped at the top of the
 * 4 GiB address space so that the 403GCX reset vector (0xFFFFFFFC) lies
 * inside it.  Change here if the PROM on your board is a different size. */
#define TIVO_S1_PROM_SIZE       (128 * KiB)
#define TIVO_S1_PROM_BASE       (0x100000000ULL - TIVO_S1_PROM_SIZE)

/* ------------------------------------------------------------------------- */
/* PowerPC 403GCX device control registers (DCRs)                            */
/*                                                                           */
/* The 403GCX on-chip peripherals are not memory mapped.  Firmware reaches   */
/* them with the mfdcr/mtdcr instructions.  QEMU's 403gcx CPU model routes   */
/* those accesses to handlers installed with ppc_dcr_register().             */
/*                                                                           */
/* The stub below stores every value and logs the write when QEMU runs with  */
/* "-d unimp".  That log of the real boot PROM shows how the firmware        */
/* programs the chip-select banks and is the main tool for confirming the    */
/* physical memory map.                                                      */
/* ------------------------------------------------------------------------- */

#define TIVO_S1_DCR_NR          0x400

#define DCR_EXISR               0x040   /* external interrupt status     */
#define DCR_EXIER               0x042   /* external interrupt enable     */
#define DCR_BRH0                0x070   /* bank register high 0 .. 7     */
#define DCR_BR0                 0x080   /* bank register 0 .. 7          */
#define DCR_BEAR                0x090   /* bus error address             */
#define DCR_BESR                0x091   /* bus error syndrome            */
#define DCR_IOCR                0x0a0   /* I/O configuration             */
#define DCR_DMACR0              0x0c0   /* DMA channel 0 control         */
#define DCR_DMASR               0x0e0   /* DMA status                    */

/*
 * TiVo FPGA register window at 0x7FD00000, plus the 403GCX external
 * interrupt state that it drives.  The 16-bit disk pairs are swapped by
 * the DMA engine just like the PIO data port does.
 */
typedef struct TivoS1Media {
    CPUPPCState *env;
    uint32_t exisr;                 /* DCR 0x40: external IRQ status   */
    uint32_t exier;                 /* DCR 0x42: external IRQ enable   */
    uint32_t board_ram_mb;          /* DRAM size strap read by the PROM */
    uint32_t status;                /* 0x7fd00010: IRQ status (bank B) */
    uint32_t mask;                  /* 0x7fd0000c: IRQ mask   (bank B) */
    uint32_t status_a;              /* 0x7fd01010: IRQ status (bank A) */
    uint32_t mask_a;                /* 0x7fd0100c: IRQ mask   (bank A) */
    uint32_t status_b;              /* 0x7fd00018: IRQ status (64..95) */
    uint32_t mask_b;                /* 0x7fd00014: IRQ mask   (64..95) */
    uint32_t status_c;              /* 0x7fd01018: IRQ status (128..159) */
    uint32_t mask_c;                /* 0x7fd01014: IRQ mask   (128..159) */
    uint32_t i2c_reg;               /* 0x7fd00100: I2C command/data   */
    uint8_t  i2c_regs[256];         /* simulated I2C device registers */
    uint8_t  i2c_read_buf[16];
    uint32_t i2c_read_pos;
    uint8_t  i2c_last_reg;
    uint8_t  i2c_tx[16];
    uint32_t i2c_tx_len;
    bool     i2c_read_mode;
    uint32_t i2c_log_count;
    char serial_line[96];
    int serial_line_len;
    uint32_t regs[0x1800 / 4];      /* other FPGA registers            */
    uint32_t dma_addr;              /* 0x7fd00220: IDE DMA address     */
    uint32_t dma_ctrl;              /* 0x7fd00224: IDE DMA control     */
    uint32_t osd_dma_addr;          /* 0x7fd00238: OSD fragment address */
    uint32_t osd_dma_ctrl;          /* 0x7fd0023c: OSD fragment control */
    uint32_t osd_dma_aux_addr;      /* 0x7fd00278: OSD DMA aux address  */
    uint32_t osd_dma_aux_ctrl;      /* 0x7fd0027c: OSD DMA aux control  */
    uint32_t osd_dma_log_count;
    uint32_t oslink_in_done[2];
    uint32_t oslink_apg_stage;
    uint32_t oslink_apg_off;
    uint32_t oslink_apg_pending;
    uint32_t oslink_apg_addr;
    uint32_t oslink_apg_len;
    bool     oslink_apg_last;
    uint32_t oslink_in_log;
    uint32_t oslink_out_log;
    uint32_t dma_pending;           /* completion bits waiting to fire */
    int dma_phase;                  /* 0 idle, 1 next irqs, 2 wait idle, 3 wait IDE */
    uint32_t dma_next_left;         /* fragment completions still to signal */
    bool ide_irq_reassert;
    bool kernel_irq;
    QEMUTimer *dma_timer;
    QEMUTimer *apg_timer;
    int apg_retry_left;
    bool apg_ulo_mode;
    uint32_t apg_ulo_log;
    uint8_t *seen;
    bool     vmpeg_log;
    uint32_t vmpeg_log_count;
    /* IR micro (AT90S2313) SPI flash programming interface at regs 0/4. */
    uint8_t irmicro_flash[2048];
    uint8_t irmicro_cmd[4];
    uint8_t irmicro_cmd_pos;
    uint8_t irmicro_rx_byte;
    uint8_t irmicro_tx_byte;
    uint8_t irmicro_next_tx;
    uint8_t irmicro_rx_bit;
    uint32_t irmicro_log_count;
    uint32_t irmicro_io_log;
    bool irmicro_enabled;
    bool irmicro_sck;
    bool irmicro_miso;
    /* CS22 OSD RAM and display state. */
    QemuConsole *con;
    uint8_t *osd_ram;
    uint32_t osd_ptr;
    uint32_t *fb;
    bool osd_dirty;
    uint32_t osd_log_count;
    QemuMutex fb_lock;
#ifdef _WIN32
    HANDLE win_thread;
    HWND win_hwnd;
    volatile LONG win_closed;
    QEMUTimer *win_timer;
#endif
} TivoS1Media;

static TivoS1Media *tivo_media;

static bool tivo_s403_irq_pending;

typedef struct TivoS1S403 TivoS1S403;
static TivoS1S403 *tivo_s403;
static void tivo_s1_s403_push_key(uint8_t code);

static bool tivo_s1_guest_r32(uint32_t addr, uint32_t *out)
{
    uint8_t b[4];

    if (addr == 0) {
        return false;
    }
    cpu_physical_memory_read(addr, b, 4);
    *out = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | b[3];
    return true;
}

#define TIVO_S1_OSD_RAM_SIZE 0x110000u
#define TIVO_S1_SCREEN_W     720
#define TIVO_S1_SCREEN_H     480

static uint16_t tivo_s1_be16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t tivo_s1_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t tivo_s1_osd_color(uint16_t c)
{
    int y = ((c >> 8) & 0xfc);
    int u = ((c >> 6) & 0x0f) * 16;
    int v = ((c >> 2) & 0x0f) * 16;
    int r, g, b;

    /* CS22 palette entries use 6-bit Y, 4-bit Cb/Cr, 2 low bits. */
    y -= 16;
    r = (298 * y + 409 * (v - 128) + 128) >> 8;
    g = (298 * y - 100 * (u - 128) - 208 * (v - 128) + 128) >> 8;
    b = (298 * y + 516 * (u - 128) + 128) >> 8;
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void tivo_s1_render_osd(TivoS1Media *s)
{
    uint8_t *osd = s->osd_ram;
    uint32_t *fb = s->fb;
    uint32_t palette[256] = { 0 };
    uint32_t off = 0;
    int region;

    qemu_mutex_lock(&s->fb_lock);
    memset(fb, 0, TIVO_S1_SCREEN_W * TIVO_S1_SCREEN_H * sizeof(uint32_t));
    if (!osd) {
        qemu_mutex_unlock(&s->fb_lock);
        return;
    }

    for (region = 0; region < 32 && off + 8 <= TIVO_S1_OSD_RAM_SIZE;
         region++) {
        uint32_t h0 = tivo_s1_be32(osd + off);
        uint32_t h1 = tivo_s1_be32(osd + off + 4);
        uint32_t row_words = (h0 >> 23) & 0xff;
        bool ct_update = (h0 >> 31) & 1;
        bool hi_color = (h0 >> 18) & 1;
        bool color_res = (h1 >> 15) & 1;
        uint32_t link = (h1 >> 16) & 0xffff;
        int top = ((h0 >> 9) & 0x1ff) * 2;
        int left = (h0 & 0x1ff) * 2;
        int height = ((h1 >> 6) & 0x1ff) * 2;
        int bpp, width, row_bytes, pal_count, data_off, y;
        bool direct, pixel_pair;

        if (h0 == 0 || h0 == 0xffffffff || row_words == 0 || height == 0) {
            break;
        }
        direct = hi_color && color_res;
        pixel_pair = ((h1 >> 5) & 1) != 0;
        if (direct) {
            bpp = 0;
        } else if (hi_color) {
            bpp = 8;
        } else if (color_res) {
            bpp = 2;
        } else {
            bpp = 4;
        }
        row_bytes = (int)row_words * 4;
        width = direct ? row_words * 4 :
                row_bytes * 8 / bpp * (pixel_pair ? 2 : 1);
        pal_count = bpp == 8 ? 256 : (bpp == 4 ? 16 :
                   (bpp == 2 ? 4 : 0));
        data_off = (int)off + 8;
        if (ct_update) {
            int i;
            for (i = 0; i < pal_count; i++) {
                if (data_off + i * 2 + 1 < (int)TIVO_S1_OSD_RAM_SIZE) {
                    palette[i] = tivo_s1_osd_color(
                        tivo_s1_be16(osd + data_off + i * 2));
                }
            }
            data_off += pal_count * 2;
        }
        if (s->osd_log_count < 120) {
            s->osd_log_count++;
            qemu_log_mask(LOG_UNIMP,
                          "tivo-s1: osd region %d at %u: %dx%d bpp=%d "
                          "direct=%d pos=%d,%d link=%u\n",
                          region, off, width, height, bpp, direct,
                          left, top, link);
        }
        if (!direct && width > 0 && height > 0 &&
            data_off >= 0 && data_off < (int)TIVO_S1_OSD_RAM_SIZE) {
            int samples = row_bytes * 8 / bpp;

            for (y = 0; y < height; y++) {
                int sy = top + y;
                const uint8_t *row;
                int s, k;

                if (sy < 0 || sy >= TIVO_S1_SCREEN_H) {
                    continue;
                }
                if ((uint64_t)data_off + (uint64_t)(y + 1) * row_bytes >
                    TIVO_S1_OSD_RAM_SIZE) {
                    break;
                }
                row = osd + data_off + (uint64_t)y * row_bytes;
                for (s = 0; s < samples; s++) {
                    uint8_t byte;
                    int idx;
                    uint32_t rgb;

                    if (bpp == 8) {
                        idx = row[s];
                    } else if (bpp == 4) {
                        byte = row[s >> 1];
                        idx = (s & 1) ? (byte & 0x0f) : (byte >> 4);
                    } else {
                        byte = row[s >> 2];
                        idx = (byte >> (6 - 2 * (s & 3))) & 3;
                    }
                    rgb = palette[idx];
                    for (k = 0; k < (pixel_pair ? 2 : 1); k++) {
                        int sx = left + s * (pixel_pair ? 2 : 1) + k;
                        if (sx >= 0 && sx < TIVO_S1_SCREEN_W) {
                            fb[sy * TIVO_S1_SCREEN_W + sx] = rgb;
                        }
                    }
                }
            }
        }
        if (link == 0) {
            break;
        }
        {
            uint32_t next = link * 32;
            if (next == 0 || next == off ||
                next + 8 > TIVO_S1_OSD_RAM_SIZE) {
                break;
            }
            off = next;
        }
    }
    qemu_mutex_unlock(&s->fb_lock);
}

#ifdef _WIN32
static void tivo_s1_win_notify(TivoS1Media *s)
{
    HWND hwnd = s->win_hwnd;

    if (hwnd) {
        PostMessageW(hwnd, WM_APP + 1, 0, 0);
    }
}

static LRESULT CALLBACK tivo_s1_win_proc(HWND hwnd, UINT msg,
                                         WPARAM wparam, LPARAM lparam)
{
    TivoS1Media *s = (TivoS1Media *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
    case WM_NCCREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lparam;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    case WM_APP + 1:
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_SIZE:
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;

        GetClientRect(hwnd, &rc);
        if (s && s->fb) {
            BITMAPINFO bmi;

            memset(&bmi, 0, sizeof(bmi));
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = TIVO_S1_SCREEN_W;
            bmi.bmiHeader.biHeight = -TIVO_S1_SCREEN_H;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(hdc, HALFTONE);
            SetBrushOrgEx(hdc, 0, 0, NULL);
            qemu_mutex_lock(&s->fb_lock);
            StretchDIBits(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                          0, 0, TIVO_S1_SCREEN_W, TIVO_S1_SCREEN_H,
                          s->fb, &bmi, DIB_RGB_COLORS, SRCCOPY);
            qemu_mutex_unlock(&s->fb_lock);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_KEYDOWN:
        switch (wparam) {
        case VK_UP:
            tivo_s1_s403_push_key(0x5f);
            return 0;
        case VK_DOWN:
            tivo_s1_s403_push_key(0x60);
            return 0;
        case VK_LEFT:
            tivo_s1_s403_push_key(0x62);
            return 0;
        case VK_RIGHT:
            tivo_s1_s403_push_key(0x61);
            return 0;
        case VK_SPACE:
            tivo_s1_s403_push_key(0x5e);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (s) {
            s->win_hwnd = NULL;
            s->win_closed = 1;
        }
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

static DWORD WINAPI tivo_s1_win_thread(LPVOID opaque)
{
    TivoS1Media *s = opaque;
    HINSTANCE hinst = GetModuleHandleW(NULL);
    WNDCLASSW wc;
    RECT rc = { 0, 0, TIVO_S1_SCREEN_W, TIVO_S1_SCREEN_H };
    HWND hwnd;
    MSG msg;

    memset(&wc, 0, sizeof(wc));
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = tivo_s1_win_proc;
    wc.hInstance = hinst;
    wc.hIcon = LoadIconW(NULL, MAKEINTRESOURCEW(32512));
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512));
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"TivoS1Screen";
    if (!RegisterClassW(&wc)) {
        s->win_closed = 1;
        return 0;
    }
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    hwnd = CreateWindowExW(0, L"TivoS1Screen", L"TiVo Series 1",
                           WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                           rc.right - rc.left, rc.bottom - rc.top,
                           NULL, NULL, hinst, s);
    if (!hwnd) {
        s->win_closed = 1;
        return 0;
    }
    SetWindowTextW(hwnd, L"TiVo Series 1");
    s->win_hwnd = hwnd;
    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetFocus(hwnd);
    UpdateWindow(hwnd);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

static void tivo_s1_win_tick(void *opaque)
{
    TivoS1Media *s = opaque;

    if (s->win_closed) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
        return;
    }
    if (s->osd_dirty && s->fb) {
        s->osd_dirty = false;
        tivo_s1_render_osd(s);
        tivo_s1_win_notify(s);
    }
    timer_mod(s->win_timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 33);
}

static void tivo_s1_win_init(TivoS1Media *s)
{
    s->win_timer = timer_new_ms(QEMU_CLOCK_REALTIME, tivo_s1_win_tick, s);
    timer_mod(s->win_timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 33);
    s->win_thread = CreateThread(NULL, 0, tivo_s1_win_thread, s, 0, NULL);
    if (s->win_thread) {
        CloseHandle(s->win_thread);
    }
}
#else
static void tivo_s1_win_notify(TivoS1Media *s)
{
    (void)s;
}

static void tivo_s1_win_init(TivoS1Media *s)
{
    (void)s;
}
#endif

static void tivo_s1_gfx_invalidate(void *opaque)
{
    TivoS1Media *s = opaque;

    s->osd_dirty = true;
}

static void tivo_s1_gfx_update(void *opaque)
{
    TivoS1Media *s = opaque;

    if (!s->con || !s->fb) {
        return;
    }
    if (s->osd_dirty) {
        s->osd_dirty = false;
        tivo_s1_render_osd(s);
    }
    dpy_gfx_update_full(s->con);
    tivo_s1_win_notify(s);
}

static const GraphicHwOps tivo_s1_gfx_ops = {
    .invalidate = tivo_s1_gfx_invalidate,
    .gfx_update = tivo_s1_gfx_update,
};

static void tivo_s1_update_irq(void)
{
    TivoS1Media *m = tivo_media;
    bool pending;

    if (!m) {
        return;
    }
    pending = ((m->status & m->mask) != 0) ||
              ((m->status_b & m->mask_b) != 0) ||
              ((m->status_a & m->mask_a) != 0) ||
              ((m->status_c & m->mask_c) != 0);
    if (pending) {
        m->exisr |= 0x10;           /* external interrupt input 4 */
    } else {
        m->exisr &= ~0x10;
    }
    if (tivo_s403_irq_pending) {
        m->exisr |= 0x08000000;     /* S403 serial IRQ 4 (EXISR bit 27) */
    } else {
        m->exisr &= ~0x08000000;
    }
    if (m->env && m->env->irq_inputs) {
        qemu_set_irq(((qemu_irq *)m->env->irq_inputs)[PPC40x_INPUT_INT],
                     (m->exisr & m->exier) != 0);
    }
}

static void tivo_s1_media_raise(uint32_t bits)
{
    if (!tivo_media) {
        return;
    }
    if ((bits & 0x80000000u) && (tivo_media->status & 0x80000000u)) {
        tivo_media->ide_irq_reassert = true;
    }
    tivo_media->status |= bits;
    tivo_s1_update_irq();
}

static void tivo_s1_dma_schedule(TivoS1Media *m, uint32_t bits)
{
    m->dma_pending = bits;
    if (m->dma_timer) {
        timer_mod(m->dma_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    } else {
        tivo_s1_media_raise(bits);
    }
}

static void tivo_s1_dma_complete(void *opaque)
{
    TivoS1Media *m = opaque;
    uint32_t bits = m->dma_pending;

    m->dma_pending = 0;
    if (bits) {
        tivo_s1_media_raise(bits);
    }
}

typedef struct TivoS1Dcr {
    uint32_t reg[TIVO_S1_DCR_NR];
} TivoS1Dcr;

static uint32_t tivo_s1_dcr_read(void *opaque, int dcrn)
{
    TivoS1Dcr *s = opaque;

    if (tivo_media && dcrn == DCR_EXISR) {
        return tivo_media->exisr;
    }
    if (tivo_media && dcrn == DCR_EXIER) {
        return tivo_media->exier;
    }
    return s->reg[dcrn];
}

static void tivo_s1_dcr_write(void *opaque, int dcrn, uint32_t val)
{
    TivoS1Dcr *s = opaque;
    uint32_t old = s->reg[dcrn];

    if (tivo_media && dcrn == DCR_EXISR) {
        tivo_media->exisr &= ~val;  /* write 1 to clear */
        tivo_s1_update_irq();
        return;
    }
    if (tivo_media && dcrn == DCR_EXIER) {
        tivo_media->exier = val;
        if (val & 0x10) {
            tivo_media->kernel_irq = true;
        }
        tivo_s1_update_irq();
        return;
    }
    s->reg[dcrn] = val;
    qemu_log_mask(LOG_UNIMP, "tivo-s1: DCR 0x%03x: 0x%08x -> 0x%08x\n",
                  dcrn, old, val);
}

static void tivo_s1_dcr_add(CPUPPCState *env, TivoS1Dcr *dcr, int dcrn)
{
    if (ppc_dcr_register(env, dcrn, dcr,
                         tivo_s1_dcr_read, tivo_s1_dcr_write) < 0) {
        error_report("tivo-s1: cannot register DCR 0x%03x", dcrn);
        exit(EXIT_FAILURE);
    }
}

static void tivo_s1_dcr_init(CPUPPCState *env)
{
    TivoS1Dcr *dcr = g_new0(TivoS1Dcr, 1);
    int i, ch, r;

    tivo_s1_dcr_add(env, dcr, DCR_EXISR);
    tivo_s1_dcr_add(env, dcr, DCR_EXIER);
    for (i = 0; i < 8; i++) {
        tivo_s1_dcr_add(env, dcr, DCR_BRH0 + i);
        tivo_s1_dcr_add(env, dcr, DCR_BR0 + i);
    }
    tivo_s1_dcr_add(env, dcr, DCR_BEAR);
    tivo_s1_dcr_add(env, dcr, DCR_BESR);
    tivo_s1_dcr_add(env, dcr, DCR_IOCR);
    /* Four DMA channels, spaced 8 DCRs apart: CR, CT, DA, SA, CC. */
    for (ch = 0; ch < 4; ch++) {
        for (r = 0; r < 5; r++) {
            tivo_s1_dcr_add(env, dcr, DCR_DMACR0 + ch * 8 + r);
        }
    }
    tivo_s1_dcr_add(env, dcr, DCR_DMASR);
}

/* ------------------------------------------------------------------------- */
/* Unmodelled device space probe                                             */
/*                                                                           */
/* The boot PROM probes several external devices in the 0x7F000000 area     */
/* (probes seen at 0x7FB00000, 0x7FB80000 and 0x7FD00000).  Until the real   */
/* devices are modelled, map a logging stub over the whole 16 MiB window so  */
/* that accesses do not fault.  Reads return zero.                           */
/* ------------------------------------------------------------------------- */

#define TIVO_S1_DEV_BASE        0x7F000000ULL
#define TIVO_S1_DEV_SIZE        (16 * MiB)
/* Log only the first few accesses to each 32-bit word. */
#define TIVO_S1_DEV_LOG_MAX     6

static void tivo_s1_i2c_command(TivoS1Media *s, uint32_t val)
{
    uint32_t flags = val & 0xff;
    uint32_t addr = (val >> 24) & 0xff;
    uint32_t resp = 0;
    int i;

    if (val == 3) {
        /* Driver abort/clear command. */
        s->i2c_reg = 0;
        return;
    }

    if (flags & 0x40) {
        /* Start of a transfer phase. */
        if (addr & 1) {
            s->i2c_read_mode = true;
            s->i2c_read_pos = 0;
            if (addr == 0x9b) {
                if (s->i2c_last_reg == 0) {
                    s->i2c_regs[0] = 0x19;  /* 25 C */
                } else if (s->i2c_last_reg == 1) {
                    s->i2c_regs[1] = 0x40;  /* conversion ready */
                }
            }
            for (i = 0; i < 16; i++) {
                s->i2c_read_buf[i] =
                    s->i2c_regs[(s->i2c_last_reg + i) & 0xff];
            }
            if (flags & 0x20) {
                resp = ((uint32_t)s->i2c_read_buf[0] << 16) |
                       ((uint32_t)s->i2c_read_buf[1] << 8);
                s->i2c_read_pos = 2;
            } else {
                resp = (uint32_t)s->i2c_read_buf[0] << 8;
                s->i2c_read_pos = 1;
            }
        } else {
            s->i2c_read_mode = false;
            s->i2c_tx_len = 0;
            if (flags & 0x20) {
                s->i2c_tx[s->i2c_tx_len++] = (val >> 16) & 0xff;
                s->i2c_tx[s->i2c_tx_len++] = (val >> 8) & 0xff;
            } else {
                s->i2c_tx[s->i2c_tx_len++] = (val >> 8) & 0xff;
            }
            s->i2c_last_reg = s->i2c_tx[0];
            if (flags & 0x04) {
                for (i = 1; i < (int)s->i2c_tx_len; i++) {
                    s->i2c_regs[(s->i2c_tx[0] + (i - 1)) & 0xff] =
                        s->i2c_tx[i];
                }
            }
        }
    } else if (s->i2c_read_mode) {
        int n = (flags & 0x80) ? 3 : ((flags & 0x20) ? 2 : 1);
        for (i = 0; i < n; i++) {
            resp |= (uint32_t)s->i2c_read_buf[
                        (s->i2c_read_pos + i) & 15] << (24 - 8 * i);
        }
        s->i2c_read_pos += n;
    } else if (s->i2c_tx_len < sizeof(s->i2c_tx) - 3) {
        if (flags & 0x80) {
            s->i2c_tx[s->i2c_tx_len++] = (val >> 24) & 0xff;
        }
        if (flags & 0x20) {
            s->i2c_tx[s->i2c_tx_len++] = (val >> 16) & 0xff;
        }
        s->i2c_tx[s->i2c_tx_len++] = (val >> 8) & 0xff;
        if ((flags & 0x04) && s->i2c_tx_len >= 2) {
            for (i = 1; i < (int)s->i2c_tx_len; i++) {
                s->i2c_regs[(s->i2c_tx[0] + (i - 1)) & 0xff] =
                    s->i2c_tx[i];
            }
        }
    }

    s->i2c_reg = resp;
    if (s->i2c_log_count < 200) {
        s->i2c_log_count++;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: i2c cmd 0x%08x -> 0x%08x\n", val, resp);
    }
    s->status |= 0x08000000u;       /* IRQ 36: I2C transfer complete */
    tivo_s1_update_irq();
}

/*
 * Media Switch DMA channel 7: CS22 OSD writer.  The kernel writes the
 * fragment guest-physical address to 0x238 and a 24-bit byte count plus
 * control bits to 0x23c.  Bit 31 starts the transfer; bit 30 marks the last
 * fragment.  Bit 15 of the FPGA status register (virq 48, "next") fires for
 * every completed fragment and bit 7 (virq 56, "idle") fires when the last
 * fragment completes.  OSD data goes straight into OSD RAM at osd_ptr.
 */
static void tivo_s1_dma_finish(TivoS1Media *s, bool ms4, uint32_t next,
                               uint32_t idle, bool last)
{
    uint32_t bits = next | (last ? idle : 0);

    if (ms4) {
        s->status_a |= bits;
    } else {
        s->status |= bits;
    }
    tivo_s1_update_irq();
}

/* Fake the 5505 init message on an OSLink input channel. */
static const uint8_t tivo_s1_apg_marker_msg[0x2c] = {
    /* OSLink header + formatted APG frame header (0x18 bytes). */
    0x00, 0x2c, 0x06, 0x03, 0xc0, 0x00, 0x00, 0x2c,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x14,
    0x00, 0x00, 0xff, 0xff, 0x08, 0x10, 0x00, 0x01,
    /* Marker object (type 0x89) with an 8-byte empty body. */
    0x89, 0x01, 0x00, 0x00, 0x6b, 0x2a, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
};

static const uint8_t tivo_s1_apg_ulo_msg[0x2c] = {
    /* Same frame header, carrying a type 0x92 Update List object.
       SCID 0x0800 matches the BootState network filter. */
    0x00, 0x2c, 0x06, 0x03, 0xc0, 0x00, 0x00, 0x2c,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x14,
    0x00, 0x00, 0xff, 0xff, 0x08, 0x00, 0x00, 0x01,
    0x92, 0x01, 0x00, 0x00, 0x6b, 0x2a, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
};

static const uint8_t *tivo_s1_apg_msg(TivoS1Media *s)
{
    return s->apg_ulo_mode ? tivo_s1_apg_ulo_msg :
                             tivo_s1_apg_marker_msg;
}

static void tivo_s1_oslink_dma_in(TivoS1Media *s, uint32_t addr, uint32_t len,
                                  int port, bool ms4, uint32_t next,
                                  uint32_t idle, bool last)
{
    uint8_t buf[0x20];
    uint32_t n = len < sizeof(buf) ? len : sizeof(buf);

    if (!s->oslink_in_done[port]) {
        memset(buf, 0, sizeof(buf));
        if (n >= 4) {
            buf[0] = 0;
            buf[1] = 0x20;
            buf[2] = 0x0a;
            buf[3] = 0x02;
        }
        cpu_physical_memory_write(addr, buf, n);
        s->oslink_in_done[port] = 1;
        if (s->oslink_in_log < 8) {
            s->oslink_in_log++;
            qemu_log_mask(LOG_UNIMP,
                          "tivo-s1: oslink in port %d init frame addr "
                          "0x%08x len %u\n", port, addr, len);
        }
        tivo_s1_dma_finish(s, ms4, next, idle, last);
        return;
    }
    if (port == 0 && s->oslink_apg_stage == 1) {
        const uint8_t *msg = tivo_s1_apg_msg(s);
        uint32_t off = s->oslink_apg_off;
        uint32_t rem = sizeof(tivo_s1_apg_marker_msg) - off;
        uint32_t chunk = rem < n ? rem : n;

        memset(buf, 0, sizeof(buf));
        if (chunk) {
            memcpy(buf, msg + off, chunk);
        }
        cpu_physical_memory_write(addr, buf, n);
        s->oslink_apg_off = off + chunk;
        s->oslink_apg_stage = 2;
        if (s->oslink_in_log < 12) {
            s->oslink_in_log++;
            qemu_log_mask(LOG_UNIMP,
                          "tivo-s1: oslink in port %d apg chunk 2 addr "
                          "0x%08x len %u off 0x%x\n",
                          port, addr, len, off);
        }
        tivo_s1_dma_finish(s, ms4, next, idle, last);
        return;
    }
    if (port == 0 && (s->oslink_apg_stage == 0 ||
                      s->oslink_apg_stage == 2)) {
        s->oslink_apg_stage = 0;
        s->oslink_apg_pending = 1;
        s->oslink_apg_addr = addr;
        s->oslink_apg_len = len;
        s->oslink_apg_last = last;
        if (s->apg_ulo_mode && s->apg_ulo_log < 40) {
            s->apg_ulo_log++;
            qemu_log_mask(LOG_UNIMP,
                          "tivo-s1: apg ulo pending addr 0x%08x len %u\n",
                          addr, len);
        }
    }
    if (s->oslink_in_log < 12) {
        s->oslink_in_log++;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: oslink in port %d waiting (addr 0x%08x "
                      "len %u)\n", port, addr, len);
    }
    return;
}

static void tivo_s1_apg_kick(TivoS1Media *s)
{
    uint8_t buf[0x20];
    uint32_t n = s->oslink_apg_len < sizeof(buf) ? s->oslink_apg_len :
                                                 sizeof(buf);

    if (s->apg_ulo_mode && s->apg_ulo_log < 40) {
        s->apg_ulo_log++;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: apg ulo kick pending=%u stage=%u len=%u\n",
                      s->oslink_apg_pending, s->oslink_apg_stage,
                      s->oslink_apg_len);
    }
    if (!s->oslink_apg_pending || s->oslink_apg_stage != 0) {
        return;
    }
    memset(buf, 0, sizeof(buf));
    memcpy(buf, tivo_s1_apg_msg(s), n);
    cpu_physical_memory_write(s->oslink_apg_addr, buf, n);
    s->oslink_apg_pending = 0;
    s->oslink_apg_off = n;
    s->oslink_apg_stage = 1;
    if (s->oslink_in_log < 12) {
        s->oslink_in_log++;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: oslink in port 0 apg chunk 1 addr 0x%08x "
                      "len %u off 0x%x\n",
                      s->oslink_apg_addr, n, 0);
    }
    tivo_s1_dma_finish(s, true, 0x00001000u, 0x00000010u,
                       s->oslink_apg_last);
}

static void tivo_s1_apg_timer_cb(void *opaque)
{
    TivoS1Media *s = opaque;

    if (s->apg_ulo_mode && s->apg_ulo_log < 40) {
        s->apg_ulo_log++;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: apg timer mode=%u retry=%d pending=%u "
                      "stage=%u\n", s->apg_ulo_mode, s->apg_retry_left,
                      s->oslink_apg_pending, s->oslink_apg_stage);
    }
    tivo_s1_apg_kick(s);
    if (s->apg_retry_left > 0) {
        s->apg_retry_left--;
        if (s->apg_retry_left > 0) {
            timer_mod(s->apg_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      500000000ULL);
        }
    }
}

static void tivo_s1_oslink_dma_out(TivoS1Media *s, uint32_t addr, uint32_t len,
                                   int port, bool ms4, uint32_t next,
                                   uint32_t idle, bool last)
{
    uint8_t buf[64];
    uint32_t n = len < sizeof(buf) ? len : sizeof(buf);
    char hex[3 * sizeof(buf) + 1];
    uint32_t i;

    if (n) {
        cpu_physical_memory_read(addr, buf, n);
    }
    if (s->oslink_out_log < 32) {
        s->oslink_out_log++;
        for (i = 0; i < n; i++) {
            snprintf(hex + i * 3, 4, "%02x ", buf[i]);
        }
        hex[n * 3] = 0;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: oslink out port %d addr 0x%08x len %u "
                      "data %s\n", port, addr, len, hex);
    }
    tivo_s1_dma_finish(s, ms4, next, idle, last);
}

static void tivo_s1_osd_dma_fragment(TivoS1Media *s, uint32_t ctrl)
{
    uint32_t len = ctrl & 0x00ffffffu;
    uint32_t start = s->osd_ptr;
    uint32_t copy = 0;
    bool last = (ctrl & 0x40000000u) != 0;

    if (start < TIVO_S1_OSD_RAM_SIZE) {
        copy = len;
        if (copy > TIVO_S1_OSD_RAM_SIZE - start) {
            copy = TIVO_S1_OSD_RAM_SIZE - start;
        }
        if (copy) {
            qemu_mutex_lock(&s->fb_lock);
            cpu_physical_memory_read(s->osd_dma_addr,
                                     s->osd_ram + start, copy);
            s->osd_ptr = start + copy;
            s->osd_dirty = true;
            qemu_mutex_unlock(&s->fb_lock);
        }
    }
    if (s->osd_dma_log_count < 32) {
        s->osd_dma_log_count++;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: osd dma addr 0x%08x len %u ctrl 0x%08x "
                      "-> osd 0x%x%s\n",
                      s->osd_dma_addr, len, ctrl, start,
                      last ? " (last)" : "");
    }
    tivo_s1_media_raise(0x00008000u | (last ? 0x00000080u : 0));
}

static void tivo_s1_irmicro_reset(TivoS1Media *s)
{
    memset(s->irmicro_cmd, 0, sizeof(s->irmicro_cmd));
    s->irmicro_cmd_pos = 0;
    s->irmicro_rx_byte = 0;
    s->irmicro_tx_byte = 0;
    s->irmicro_next_tx = 0;
    s->irmicro_rx_bit = 0;
    s->irmicro_miso = false;
    s->irmicro_sck = (s->regs[1] & 0x20000000u) != 0;
}

static uint8_t tivo_s1_irmicro_read_byte(TivoS1Media *s)
{
    uint32_t addr = (((uint32_t)s->irmicro_cmd[1] & 3u) << 8) |
                    s->irmicro_cmd[2];

    switch (s->irmicro_cmd[0]) {
    case 0x30:  /* Read signature */
        if (s->irmicro_cmd[2] == 0) {
            return 0x1e;
        }
        if (s->irmicro_cmd[2] == 1) {
            return 0x91;
        }
        if (s->irmicro_cmd[2] == 2) {
            return 0x01;
        }
        return 0x00;
    case 0x20:  /* Read program memory, low byte */
        return s->irmicro_flash[(addr & 0x3ffu) * 2];
    case 0x28:  /* Read program memory, high byte */
        return s->irmicro_flash[(addr & 0x3ffu) * 2 + 1];
    default:
        return 0x00;
    }
}

static void tivo_s1_irmicro_exec(TivoS1Media *s, uint8_t data)
{
    uint8_t op = s->irmicro_cmd[0];
    uint8_t op1 = s->irmicro_cmd[1];
    uint32_t addr = (((uint32_t)op1 & 3u) << 8) | s->irmicro_cmd[2];

    if (!(op == 0xac || op == 0x30 || op == 0x20 || op == 0x28 ||
          op == 0x40 || op == 0x48) && s->irmicro_log_count < 256) {
        s->irmicro_log_count++;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: irmicro cmd %02x %02x %02x %02x\n",
                      s->irmicro_cmd[0], s->irmicro_cmd[1],
                      s->irmicro_cmd[2], data);
    }
    switch (op) {
    case 0xac:
        if (op1 == 0x80) {  /* Chip erase */
            memset(s->irmicro_flash, 0xff, sizeof(s->irmicro_flash));
        }
        break;
    case 0x40:  /* Write program memory, low byte */
        if (addr < 1024) {
            s->irmicro_flash[addr * 2] = data;
        }
        break;
    case 0x48:  /* Write program memory, high byte */
        if (addr < 1024) {
            s->irmicro_flash[addr * 2 + 1] = data;
        }
        break;
    default:
        break;
    }
}

static void tivo_s1_irmicro_rx(TivoS1Media *s, uint8_t b)
{
    uint8_t pos = s->irmicro_cmd_pos;

    s->irmicro_cmd[pos] = b;
    switch (pos) {
    case 0:
        s->irmicro_cmd_pos = 1;
        s->irmicro_next_tx = b;
        break;
    case 1:
        s->irmicro_cmd_pos = 2;
        s->irmicro_next_tx = b;
        break;
    case 2:
        s->irmicro_cmd_pos = 3;
        s->irmicro_next_tx = tivo_s1_irmicro_read_byte(s);
        break;
    default:
        s->irmicro_cmd_pos = 0;
        tivo_s1_irmicro_exec(s, b);
        s->irmicro_next_tx = 0x00;
        break;
    }
}

static void tivo_s1_irmicro_sck(TivoS1Media *s, bool level)
{
    if (level == s->irmicro_sck) {
        return;
    }
    s->irmicro_sck = level;
    if (!s->irmicro_enabled) {
        return;
    }
    if (level) {  /* Rising edge: sample MOSI. */
        bool mosi = (s->regs[1] & 0x40000000u) != 0;

        s->irmicro_rx_byte = (uint8_t)((s->irmicro_rx_byte << 1) |
                                       (mosi ? 1 : 0));
        s->irmicro_rx_bit++;
        if (s->irmicro_rx_bit == 8) {
            uint8_t b = s->irmicro_rx_byte;

            s->irmicro_rx_byte = 0;
            tivo_s1_irmicro_rx(s, b);
        }
    } else {  /* Falling edge: shift out MISO. */
        if (s->irmicro_rx_bit == 8) {
            s->irmicro_rx_bit = 0;
            s->irmicro_tx_byte = s->irmicro_next_tx;
        } else {
            s->irmicro_tx_byte = (uint8_t)(s->irmicro_tx_byte << 1);
        }
        s->irmicro_miso = (s->irmicro_tx_byte & 0x80u) != 0;
    }
}

static uint64_t tivo_s1_dev_read(void *opaque, hwaddr addr, unsigned size)
{
    TivoS1Media *s = opaque;
    hwaddr a = (hwaddr)TIVO_S1_DEV_BASE + addr;
    uint32_t idx = addr >> 2;
    uint32_t rel = addr - 0xd00000;
    uint32_t val = 0;

    switch (rel) {
    case 0x04:
        val = (s->regs[1] & ~0x80000000u) |
              (s->irmicro_miso ? 0x80000000u : 0);
        break;
    case 0x0c:
        val = s->mask;
        break;
    case 0x10:
        val = s->status;
        break;
    case 0x14:
        val = s->mask_b;
        break;
    case 0x18:
        val = s->status_b;
        break;
    case 0x100:
        val = s->i2c_reg;
        break;
    case 0x200128:
        /* 0xFFF00128: board DRAM size in MiB (8, 16 or 32). */
        val = s->board_ram_mb;
        break;
    case 0x20012c:
        /* 0xFFF0012C: PROM video configuration (5 = Combo box). */
        val = 5;
        break;
    case 0x100c:
        val = s->mask_a;
        break;
    case 0x1600:
        /* Media Switch version; the driver requires one of 0xABCDxxxx. */
        val = 0xABCD0100u; /* MS4: enables second digital input channels */
        break;
    case 0x1010:
        val = s->status_a;
        if ((s->status & s->mask) != 0 ||
            (s->status_b & s->mask_b) != 0) {
            val |= 0x80000000u;  /* legacy interrupt summary for MS2 */
        }
        break;
    case 0x1014:
        val = s->mask_c;
        break;
    case 0x1018:
        val = s->status_c;
        break;
    case 0x238:
        val = s->osd_dma_addr;
        break;
    case 0x23c:
        val = s->osd_dma_ctrl;
        break;
    case 0x278:
        val = s->osd_dma_aux_addr;
        break;
    case 0x27c:
        val = s->osd_dma_aux_ctrl;
        break;
    default:
        if (rel < sizeof(s->regs)) {
            val = s->regs[rel >> 2];
        }
        break;
    }
    if (s->seen[idx] < TIVO_S1_DEV_LOG_MAX &&
        !(addr >= 0x00f00000u && addr < 0x00f20000u)) {
        if (s->seen[idx] < 255) {
            s->seen[idx]++;
        }
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: fpga read 0x%08" HWADDR_PRIx
                      " size %u -> 0x%08x\n",
                      a, size, val);
    }
    if (s->vmpeg_log && s->vmpeg_log_count < 60000 &&
        ((rel >= 0x200 && rel < 0x300) ||
         (rel >= 0x600 && rel < 0x700) ||
         (rel >= 0x1200 && rel < 0x1300))) {
        s->vmpeg_log_count++;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: VMPEG read rel=0x%03x a=0x%08" HWADDR_PRIx
                      " size=%u val=0x%08x\n",
                      (unsigned)rel, a, size, val);
    }
    return val;
}

static void tivo_s1_dev_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    TivoS1Media *s = opaque;
    hwaddr a = (hwaddr)TIVO_S1_DEV_BASE + addr;
    uint32_t idx = addr >> 2;
    uint32_t rel = addr - 0xd00000;

    if (rel == 0x608 || rel == 0x60c || rel == 0x610) {
        s->vmpeg_log = true;
    }
    if (s->vmpeg_log && s->vmpeg_log_count < 60000 &&
        ((rel >= 0x200 && rel < 0x300) ||
         (rel >= 0x600 && rel < 0x700) ||
         (rel >= 0x1200 && rel < 0x1300))) {
        s->vmpeg_log_count++;
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: VMPEG write rel=0x%03x a=0x%08" HWADDR_PRIx
                      " size=%u val=0x%" PRIx64 "\n",
                      (unsigned)rel, a, size, val);
    }

    if (s->seen[idx] < TIVO_S1_DEV_LOG_MAX) {
        if (s->seen[idx] < 255) {
            s->seen[idx]++;
        }
        qemu_log_mask(LOG_UNIMP,
                      "tivo-s1: fpga write 0x%08" HWADDR_PRIx
                      " size %u val 0x%" PRIx64 "\n",
                      a, size, val);
    }
    switch (rel) {
    case 0x00: {
        uint32_t old = s->regs[0];

        s->regs[0] = (uint32_t)val;
        if ((old ^ s->regs[0]) & 0x00004000u) {
            if (s->irmicro_io_log < 200) {
                s->irmicro_io_log++;
                qemu_log_mask(LOG_UNIMP,
                              "tivo-s1: irmicro reg0 0x%08x\n",
                              s->regs[0]);
            }
        }
        if ((s->regs[0] & 0x00004000u) != 0) {
            if (!s->irmicro_enabled) {
                s->irmicro_enabled = true;
                tivo_s1_irmicro_reset(s);
            }
        } else if (s->irmicro_enabled) {
            s->irmicro_enabled = false;
            tivo_s1_irmicro_reset(s);
        }
        break;
    }
    case 0x04: {
        s->regs[1] = (uint32_t)val & ~0x80000000u;
        tivo_s1_irmicro_sck(s, (s->regs[1] & 0x20000000u) != 0);
        break;
    }
    case 0x0c:
        s->mask = (uint32_t)val;
        tivo_s1_update_irq();
        break;
    case 0x10:
        s->status &= ~(uint32_t)val;    /* write 1 to clear */
        if ((val & 0x80000000u) && s->ide_irq_reassert) {
            s->status |= 0x80000000u;
            s->ide_irq_reassert = false;
        }
        if (s->dma_phase == 1 && (val & 0x1000u)) {
            if (s->dma_next_left > 0) {
                s->dma_next_left--;
                tivo_s1_dma_schedule(s, 0x1000u);
            } else {
                s->dma_phase = 2;
                tivo_s1_dma_schedule(s, 0x10u);
            }
        } else if (s->dma_phase == 2 && (val & 0x10u)) {
            s->dma_phase = 3;
            tivo_s1_dma_schedule(s, 0x80000000u);
        } else if (s->dma_phase == 3 && (val & 0x80000000u)) {
            s->dma_phase = 0;
        }
        tivo_s1_update_irq();
        break;
    case 0x14:
        s->mask_b = (uint32_t)val;
        tivo_s1_update_irq();
        break;
    case 0x18:
        s->status_b &= ~(uint32_t)val;  /* write 1 to clear */
        tivo_s1_update_irq();
        break;
    case 0x100:
        tivo_s1_i2c_command(s, (uint32_t)val);
        break;
    case 0x100c:
        s->mask_a = (uint32_t)val;
        tivo_s1_update_irq();
        break;
    case 0x1010:
        s->status_a &= ~(uint32_t)val;  /* write 1 to clear */
        tivo_s1_update_irq();
        break;
    case 0x1014:
        s->mask_c = (uint32_t)val;
        tivo_s1_update_irq();
        break;
    case 0x1018:
        s->status_c &= ~(uint32_t)val;  /* write 1 to clear */
        tivo_s1_update_irq();
        break;
    case 0x630:
        /* CS22 command port: bit 0 is the busy flag. */
        s->regs[rel >> 2] = (uint32_t)val & ~1u;
        break;
    case 0x640:
    case 0x644:
    case 0x648:
        s->regs[rel >> 2] = (uint32_t)val;
        break;
    case 0x64c:
        /* CS22 OSD command/status: bit 15 is the busy flag. */
        s->regs[rel >> 2] = (uint32_t)val & ~0x8001u;
        break;
    case 0x650:
        /* OSD word address (8-byte units). */
        s->regs[rel >> 2] = (uint32_t)val;
        qemu_mutex_lock(&s->fb_lock);
        s->osd_ptr = (uint32_t)val << 3;
        qemu_mutex_unlock(&s->fb_lock);
        break;
    case 0x654:
        /* OSD data port: each write adds a big-endian 16-bit word. */
        if (s->osd_ram && s->osd_ptr + 1 < TIVO_S1_OSD_RAM_SIZE) {
            qemu_mutex_lock(&s->fb_lock);
            s->osd_ram[s->osd_ptr] = (uint8_t)(val >> 8);
            s->osd_ram[s->osd_ptr + 1] = (uint8_t)val;
            s->osd_ptr += 2;
            s->osd_dirty = true;
            qemu_mutex_unlock(&s->fb_lock);
        }
        break;
    case 0x220:
        s->dma_addr = (uint32_t)val;
        break;
    case 0x224:
        s->dma_ctrl = (uint32_t)val;
        break;
    case 0x228:
        s->regs[rel >> 2] = (uint32_t)val;
        break;
    case 0x22c:
        s->regs[rel >> 2] = (uint32_t)val;
        if (val & 0x80000000u) {
            bool last = (val & 0x40000000u) != 0;
            tivo_s1_media_raise(0x00002000u | (last ? 0x00000020u : 0));
        }
        break;
    case 0x238:
        s->osd_dma_addr = (uint32_t)val;
        break;
    case 0x214:
        s->regs[rel >> 2] = (uint32_t)val;
        if (val & 0x80000000u) {
            bool last = (val & 0x40000000u) != 0;
            tivo_s1_oslink_dma_in(s, s->regs[0x210 >> 2],
                                  (uint32_t)val & 0x00ffffffu, 1, false,
                                  0x00000400u, 0x00000004u, last);
        }
        break;
    case 0x23c:
        s->osd_dma_ctrl = (uint32_t)val;
        if (val & 0x80000000u) {
            tivo_s1_osd_dma_fragment(s, (uint32_t)val);
        }
        break;
    case 0x278:
        s->osd_dma_aux_addr = (uint32_t)val;
        break;
    case 0x27c:
        s->osd_dma_aux_ctrl = (uint32_t)val;
        break;
    case 0x1204:
    case 0x120c:
    case 0x1214:
    case 0x121c:
    case 0x1234:
        s->regs[rel >> 2] = (uint32_t)val;
        if (val & 0x80000000u) {
            qemu_log_mask(LOG_UNIMP,
                          "tivo-s1: ms4 dma rel 0x%x addr 0x%08x len %u\n",
                          rel, s->regs[(rel - 4) >> 2],
                          (uint32_t)val & 0x00ffffffu);
        }
        break;
    case 0x1224:
        s->regs[rel >> 2] = (uint32_t)val;
        if (val & 0x80000000u) {
            bool last = (val & 0x40000000u) != 0;
            tivo_s1_oslink_dma_in(s, s->regs[0x1220 >> 2],
                                  (uint32_t)val & 0x00ffffffu, 0, true,
                                  0x00001000u, 0x00000010u, last);
        }
        break;
    case 0x122c:
        s->regs[rel >> 2] = (uint32_t)val;
        if (val & 0x80000000u) {
            bool last = (val & 0x40000000u) != 0;
            tivo_s1_oslink_dma_out(s, s->regs[0x1228 >> 2],
                                   (uint32_t)val & 0x00ffffffu, 0, true,
                                   0x00002000u, 0x00000020u, last);
        }
        break;
    case 0x123c:
        s->regs[rel >> 2] = (uint32_t)val;
        if (val & 0x80000000u) {
            bool last = (val & 0x40000000u) != 0;
            tivo_s1_oslink_dma_out(s, s->regs[0x1238 >> 2],
                                   (uint32_t)val & 0x00ffffffu, 1, true,
                                   0x00008000u, 0x00000080u, last);
        }
        break;
    default:
        if (rel < sizeof(s->regs)) {
            s->regs[rel >> 2] = (uint32_t)val;
        }
        break;
    }
}

static const MemoryRegionOps tivo_s1_dev_ops = {
    .read = tivo_s1_dev_read,
    .write = tivo_s1_dev_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ------------------------------------------------------------------------- */
/* EXAR 16C2550 dual UART (minimal 16550 register model)                     */
/*                                                                           */
/* The PROM talks to the console UARTs at 0x7FB00000 and 0x7FB80000.  Each   */
/* 16550 register set is 8 bytes: 0 = data, 4 = modem control, 5 = line      */
/* status, 7 = scratch.  The transmitter is always ready.  Receive data is  */
/* buffered in a small FIFO fed from the QEMU serial backend (serial_hd).    */
/* ------------------------------------------------------------------------- */

#define TIVO_S1_UART1_BASE      0x7FB00000ULL
#define TIVO_S1_UART2_BASE      0x7FB80000ULL
#define TIVO_S1_UART_SIZE       8
#define TIVO_S1_UART_RX_SIZE    16

typedef struct TivoS1Uart {
    uint8_t reg[TIVO_S1_UART_SIZE];
    const char *name;
    CharBackend chr;
    bool chr_ready;
    uint8_t rx_fifo[TIVO_S1_UART_RX_SIZE];
    int rx_head, rx_tail, rx_count;
} TivoS1Uart;

static int tivo_s1_uart_can_receive(void *opaque)
{
    TivoS1Uart *s = opaque;

    return TIVO_S1_UART_RX_SIZE - s->rx_count;
}

static void tivo_s1_uart_receive(void *opaque, const uint8_t *buf, int size)
{
    TivoS1Uart *s = opaque;
    int i;

    for (i = 0; i < size && s->rx_count < TIVO_S1_UART_RX_SIZE; i++) {
        s->rx_fifo[s->rx_tail] = buf[i];
        s->rx_tail = (s->rx_tail + 1) % TIVO_S1_UART_RX_SIZE;
        s->rx_count++;
    }
}

static uint64_t tivo_s1_uart_read(void *opaque, hwaddr addr, unsigned size)
{
    TivoS1Uart *s = opaque;
    uint8_t reg = addr & (TIVO_S1_UART_SIZE - 1);

    switch (reg) {
    case 0: /* RBR */
        if (s->rx_count > 0) {
            uint8_t c = s->rx_fifo[s->rx_head];
            s->rx_head = (s->rx_head + 1) % TIVO_S1_UART_RX_SIZE;
            s->rx_count--;
            if (s->chr_ready) {
                qemu_chr_fe_accept_input(&s->chr);
            }
            return c;
        }
        return 0;
    case 2: /* IIR: no interrupt pending */
        return 0x01;
    case 5: /* LSR: THRE/TEMT set, DR set when RX FIFO has data */
        return 0x60 | (s->rx_count > 0 ? 0x01 : 0);
    default:
        return s->reg[reg];
    }
}

static void tivo_s1_uart_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    TivoS1Uart *s = opaque;
    uint8_t reg = addr & (TIVO_S1_UART_SIZE - 1);
    uint8_t c = val & 0xff;

    s->reg[reg] = val;
    if (reg == 0) {
        qemu_log_mask(LOG_UNIMP, "tivo-s1: %s tx 0x%02x '%c'\n", s->name,
                      (unsigned)c,
                      (c >= 0x20 && c < 0x7f) ? (char)c : '.');
        if (tivo_media && strstr(s->name, "uart1")) {
            TivoS1Media *m = tivo_media;

            if (c == '\r' || c == '\n') {
                if (m->serial_line_len > 0) {
                    m->serial_line[m->serial_line_len] = 0;
                    if (strstr(m->serial_line, "ApgManager Transition")) {
                        if (strstr(m->serial_line, "to ACQUIRE_MARKER")) {
                            m->apg_retry_left = 60;
                            m->apg_ulo_mode = false;
                            timer_mod(m->apg_timer,
                                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                      3000000000ULL);
                        } else if (strstr(m->serial_line, "to BOOT")) {
                            m->apg_retry_left = 300;
                            m->apg_ulo_mode = true;
                            timer_mod(m->apg_timer,
                                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                      2000000000ULL);
                        } else {
                            m->apg_retry_left = 0;
                        }
                    }
                    m->serial_line_len = 0;
                }
            } else if (c >= 0x20 && c < 0x7f && m->serial_line_len < 90) {
                m->serial_line[m->serial_line_len++] = (char)c;
            }
        }
        if (s->chr_ready) {
            qemu_chr_fe_write(&s->chr, &c, 1);
        }
    }
}

static const MemoryRegionOps tivo_s1_uart_ops = {
    .read = tivo_s1_uart_read,
    .write = tivo_s1_uart_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static void tivo_s1_uart_init(MemoryRegion *sysmem, hwaddr base,
                              const char *name, int serial_index)
{
    TivoS1Uart *s = g_new0(TivoS1Uart, 1);
    MemoryRegion *mr = g_new(MemoryRegion, 1);
    Chardev *chr = serial_index >= 0 ? serial_hd(serial_index) : NULL;

    s->name = name;
    if (chr) {
        qemu_chr_fe_init(&s->chr, chr, &error_abort);
        qemu_chr_fe_set_handlers(&s->chr, tivo_s1_uart_can_receive,
                                 tivo_s1_uart_receive, NULL, NULL, s, NULL,
                                 true);
        s->chr_ready = true;
    }
    memory_region_init_io(mr, NULL, &tivo_s1_uart_ops, s, name,
                          TIVO_S1_UART_SIZE);
    memory_region_add_subregion_overlap(sysmem, base, mr, 1);
    {
        MemoryRegion *alias = g_new(MemoryRegion, 1);
        memory_region_init_alias(alias, NULL, name, mr, 0,
                                 TIVO_S1_UART_SIZE);
        memory_region_add_subregion_overlap(sysmem, base + TIVO_S1_ADDR_OFFSET,
                                            alias, 1);
    }
}

/* ------------------------------------------------------------------------- */
/* S403 serial controller (ttyS0)                                            */
/*                                                                           */
/* Linux maps the S403 port at virtual 0xf4100000 to physical 0x40000000.    */
/* The driver uses status at +0 (bit 7 = RX ready, bit 1 = TX interrupt      */
/* pending, bit 2 = transmitter ready), control at +8 (bit 5 = TX interrupt  */
/* enable), and data at +9.                                                  */
/* ------------------------------------------------------------------------- */

#define TIVO_S1_S403_BASE       0x40000000ULL
#define TIVO_S1_S403_SIZE       0x1000

struct TivoS1S403 {
    uint8_t reg[16];
    CharBackend chr;
    bool chr_ready;
    uint8_t rx_fifo[64];
    int rx_head, rx_tail, rx_count;
    uint32_t rx_log;
};

static void tivo_s1_s403_update_irq(TivoS1S403 *s)
{
    bool pending = (s->reg[8] & 0x20) != 0 || s->rx_count > 0;

    if (tivo_s403_irq_pending != pending) {
        tivo_s403_irq_pending = pending;
        tivo_s1_update_irq();
    }
}

static int tivo_s1_s403_can_receive(void *opaque)
{
    TivoS1S403 *s = opaque;

    return 64 - s->rx_count;
}

static void tivo_s1_s403_receive(void *opaque, const uint8_t *buf, int size)
{
    TivoS1S403 *s = opaque;
    int i;

    for (i = 0; i < size && s->rx_count < (int)sizeof(s->rx_fifo); i++) {
        s->rx_fifo[s->rx_tail] = buf[i];
        s->rx_tail = (s->rx_tail + 1) % sizeof(s->rx_fifo);
        s->rx_count++;
    }
    if (s->rx_count > 0) {
        tivo_s1_s403_update_irq(s);
    }
}

static void tivo_s1_s403_push_byte(TivoS1S403 *s, uint8_t c)
{
    if (s->rx_count >= (int)sizeof(s->rx_fifo)) {
        return;
    }
    s->rx_fifo[s->rx_tail] = c;
    s->rx_tail = (s->rx_tail + 1) % sizeof(s->rx_fifo);
    s->rx_count++;
}

static void tivo_s1_s403_push_key(uint8_t code)
{
    TivoS1S403 *s = tivo_s403;
    int i;
    /* H8 micro remote packet: type 6 (Sony StandAlone), device 0x135a,
       7-bit remote command in byte 1. */
    uint8_t pkt[6] = { 0xb6, code & 0x7f, 0x5a, 0x26, 0x00, 0x00 };

    if (!s) {
        return;
    }
    for (i = 0; i < 6; i++) {
        tivo_s1_s403_push_byte(s, pkt[i]);
    }
    qemu_log_mask(LOG_UNIMP, "tivo-s1: s403 inject key 0x%02x\n",
                  (unsigned)(code & 0x7f));
    tivo_s1_s403_update_irq(s);
}

static uint64_t tivo_s1_s403_read(void *opaque, hwaddr addr, unsigned size)
{
    TivoS1S403 *s = opaque;

    switch (addr) {
    case 0: /* status: transmitter ready; bit7 = RX data available */
        if (s->rx_count > 0 && s->rx_log < 32) {
            s->rx_log++;
            qemu_log_mask(LOG_UNIMP,
                          "tivo-s1: s403 status rx=%d -> 0x86\n",
                          s->rx_count);
        }
        return 0x06 | (s->rx_count > 0 ? 0x80 : 0);
    case 9: /* receive data */
        if (s->rx_count > 0) {
            uint8_t c = s->rx_fifo[s->rx_head];

            s->rx_head = (s->rx_head + 1) % sizeof(s->rx_fifo);
            s->rx_count--;
            qemu_log_mask(LOG_UNIMP, "tivo-s1: s403 rx 0x%02x\n", c);
            tivo_s1_s403_update_irq(s);
            return c;
        }
        return 0;
    default:
        return addr < sizeof(s->reg) ? s->reg[addr] : 0;
    }
}

static void tivo_s1_s403_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    TivoS1S403 *s = opaque;
    uint8_t c = val & 0xff;

    if (addr == 9) { /* transmit data */
        qemu_log_mask(LOG_UNIMP, "tivo-s1: s403 tx 0x%02x '%c'\n", c,
                      (c >= 0x20 && c < 0x7f) ? (char)c : '.');
        return;
    }
    if (addr == 0) { /* command */
        return;
    }
    if (addr < sizeof(s->reg)) {
        s->reg[addr] = c;
        if (addr == 8) {
            qemu_log_mask(LOG_UNIMP, "tivo-s1: s403 ctrl 0x%02x\n", c);
            tivo_s1_s403_update_irq(s);
        }
    }
}

static const MemoryRegionOps tivo_s1_s403_ops = {
    .read = tivo_s1_s403_read,
    .write = tivo_s1_s403_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static void tivo_s1_s403_init(MemoryRegion *sysmem)
{
    TivoS1S403 *s = g_new0(TivoS1S403, 1);
    MemoryRegion *mr = g_new(MemoryRegion, 1);
    Chardev *chr = serial_hd(1);

    if (chr) {
        qemu_chr_fe_init(&s->chr, chr, &error_abort);
        qemu_chr_fe_set_handlers(&s->chr, tivo_s1_s403_can_receive,
                                 tivo_s1_s403_receive, NULL, NULL, s, NULL,
                                 true);
        s->chr_ready = true;
    }
    tivo_s403 = s;
    memory_region_init_io(mr, NULL, &tivo_s1_s403_ops, s, "tivo-s1.s403",
                          TIVO_S1_S403_SIZE);
    memory_region_add_subregion(sysmem, TIVO_S1_S403_BASE, mr);
}

/* ------------------------------------------------------------------------- */
/* TiVo FPGA IDE controller                                                  */
/*                                                                           */
/* The PROM IDE driver uses the TiVo FPGA register window at 0x7FD00400:    */
/*   0x00  data (16-bit ATA data port in the low half of a 32-bit register)  */
/*   0x04  error (read) / features (write)                                  */
/*   0x08  sector count                                                     */
/*   0x0C  sector number / LBA0                                            */
/*   0x10  cylinder low / LBA1                                             */
/*   0x14  cylinder high / LBA2                                            */
/*   0x18  device/head                                                     */
/*   0x1C  status (read) / command (write)                                 */
/*   0x38  alternate status (read) / device control (write)               */
/*                                                                           */
/* The drive stores 16-bit pairs swapped relative to normal big-endian     */
/* data.  A word read from the data register is the little-endian 16-bit   */
/* value of the raw on-disk pair; the PROM stores it with sth, which puts  */
/* the normal byte order in memory.  Do not swap the disk image contents.  */
/* ------------------------------------------------------------------------- */

#define TIVO_S1_IDE_BASE        0x7FD00400ULL
#define TIVO_S1_IDE_SIZE        0x100

#define TIVO_S1_IDE_DATA        0x00
#define TIVO_S1_IDE_ERROR       0x04
#define TIVO_S1_IDE_FEATURES    0x04
#define TIVO_S1_IDE_COUNT       0x08
#define TIVO_S1_IDE_LBA0        0x0C
#define TIVO_S1_IDE_LBA1        0x10
#define TIVO_S1_IDE_LBA2        0x14
#define TIVO_S1_IDE_DEVHEAD     0x18
#define TIVO_S1_IDE_STATUS      0x1C
#define TIVO_S1_IDE_COMMAND     0x1C
#define TIVO_S1_IDE_CTRL        0x38
#define TIVO_S1_IDE_ALT_STATUS  0x38

#define TIVO_S1_IDE_SR_ERR      0x01
#define TIVO_S1_IDE_SR_DRQ      0x08
#define TIVO_S1_IDE_SR_DSC      0x10
#define TIVO_S1_IDE_SR_DRDY     0x40
#define TIVO_S1_IDE_SR_BSY      0x80

typedef struct TivoS1Ide {
    BlockBackend *blk;
    uint8_t error;
    uint8_t features;
    uint8_t count;
    uint8_t lba0, lba1, lba2;
    uint8_t devhead;
    uint8_t ctrl;
    uint8_t status;
    uint8_t cmd;
    uint16_t data[256];
    int data_pos;
    int data_len;
    uint32_t write_lba;
    uint32_t pio_lba;
    int pio_remaining;
    bool writing;
    uint64_t total_sectors;
    bool pio_fixup;
    uint32_t pio_fixup_bhs;
    uint32_t pio_write_sectors;
    uint32_t pio_sectors_done;
    uint32_t pio_rq;
} TivoS1Ide;

static void tivo_s1_ide_ida_string(uint16_t *dst, const char *str, int words)
{
    int i;

    for (i = 0; i < words; i++) {
        char c0 = (2 * i < (int)strlen(str)) ? str[2 * i] : ' ';
        char c1 = (2 * i + 1 < (int)strlen(str)) ? str[2 * i + 1] : ' ';
        dst[i] = ((uint16_t)(uint8_t)c0 << 8) | (uint8_t)c1;
    }
}

static void tivo_s1_ide_identify(TivoS1Ide *s)
{
    uint16_t *id = s->data;
    uint32_t total = (uint32_t)s->total_sectors;
    int i;
    uint32_t sum = 0;

    memset(id, 0, sizeof(s->data));
    id[0] = 0x0040;                 /* fixed disk */
    id[1] = 16383;                  /* cylinders */
    id[3] = 16;                     /* heads */
    id[6] = 63;                     /* sectors per track */
    tivo_s1_ide_ida_string(&id[10], "TIVO-S1-000000000001", 10);
    tivo_s1_ide_ida_string(&id[23], "TIVO 1.0", 4);
    tivo_s1_ide_ida_string(&id[27], "TIVO SERIES 1 DISK", 20);
    id[20] = 0x0003;                /* buffer type */
    id[22] = 0x0004;                /* firmware revision */
    id[47] = 0x8000;                /* max sectors per interrupt (16) */
    id[49] = 0x0200;                /* LBA supported */
    id[51] = 0x0200;                /* PIO timing mode */
    id[53] = 0x0001;                /* words 54-58 valid */
    id[54] = 16383;
    id[55] = 16;
    id[56] = 63;
    id[57] = (uint16_t)(total & 0xffff);
    id[58] = (uint16_t)(total >> 16);
    id[60] = (uint16_t)(total & 0xffff);
    id[61] = (uint16_t)(total >> 16);
    id[62] = 0x0000;
    id[63] = 0x0007;                /* multiword DMA modes */
    id[64] = 0x0003;                /* PIO modes 3 and 4 */
    id[65] = 120;
    id[66] = 120;
    id[67] = 120;
    id[68] = 120;
    id[80] = 0x0000;

    for (i = 0; i < 255; i++) {
        sum += id[i];
    }
    id[255] = (uint16_t)(0u - sum);
    s->data_len = 256;
    s->data_pos = 0;
}

static uint32_t tivo_s1_ide_lba(TivoS1Ide *s)
{
    return (uint32_t)s->lba0 | ((uint32_t)s->lba1 << 8) |
           ((uint32_t)s->lba2 << 16) |
           ((uint32_t)(s->devhead & 0x0f) << 24);
}

static void tivo_s1_ide_reset(TivoS1Ide *s)
{
    s->error = 0x01;                /* reset diagnostic: master passed */
    s->status = TIVO_S1_IDE_SR_DRDY | TIVO_S1_IDE_SR_DSC;
    s->data_pos = s->data_len = 0;
    s->writing = false;
}

static bool tivo_s1_guest_w32(uint32_t addr, uint32_t val)
{
    uint8_t b[4];

    if (addr == 0) {
        return false;
    }
    b[0] = (uint8_t)(val >> 24);
    b[1] = (uint8_t)(val >> 16);
    b[2] = (uint8_t)(val >> 8);
    b[3] = (uint8_t)val;
    cpu_physical_memory_write(addr, b, 4);
    return true;
}

static bool tivo_s1_ide_prepare_pio_write(TivoS1Ide *s, uint32_t lba)
{
    CPUState *cs = qemu_get_cpu(0);
    CPUPPCState *env = cs ? &((PowerPCCPU *)cs)->env : NULL;
    uint32_t rq, nr, bh, off = 0, count = 0, i;
    uint8_t *buf;

    if (!env || !s->blk) {
        return false;
    }
    rq = (uint32_t)env->gpr[30];
    if (rq < 0x80000000u || rq >= 0x81000000u ||
        !tivo_s1_guest_r32(rq + 0x14u, &nr) || nr == 0 || nr > 256 ||
        !tivo_s1_guest_r32(rq + 0x24u, &bh) || bh == 0) {
        return false;
    }
    buf = g_malloc((size_t)nr * 512);
    while (bh != 0) {
        uint32_t bsize = 0, bdata = 0, bnext = 0;

        if (bh < 0x80000000u || bh >= 0x81000000u || count >= 256 ||
            !tivo_s1_guest_r32(bh + 0x20u, &bsize) ||
            !tivo_s1_guest_r32(bh + 0x24u, &bdata) ||
            !tivo_s1_guest_r32(bh + 0x40u, &bnext) ||
            bdata == 0 || bsize == 0 || (bsize & 511u) ||
            off + bsize > (uint32_t)nr * 512) {
            g_free(buf);
            return false;
        }
        cpu_physical_memory_read(bdata, buf + off, bsize);
        off += bsize;
        count++;
        bh = bnext;
    }
    if (off != (uint32_t)nr * 512) {
        g_free(buf);
        return false;
    }
    for (i = 0; i < off; i += 2) {
        uint8_t t = buf[i];
        buf[i] = buf[i + 1];
        buf[i + 1] = t;
    }
    if (blk_pwrite(s->blk, (int64_t)lba * 512, buf, off, 0) < 0) {
        g_free(buf);
        return false;
    }
    g_free(buf);
    s->pio_fixup = true;
    s->pio_fixup_bhs = count;
    s->pio_write_sectors = nr;
    s->pio_sectors_done = 0;
    s->pio_rq = rq;
    qemu_log_mask(LOG_UNIMP,
                  "tivo-s1: PIO write fixup LBA %u sectors %u bhs %u\n",
                  lba, nr, count);
    return true;
}

static uint32_t tivo_s1_ide_dma_chain(TivoS1Ide *s, uint32_t lba, bool write,
                                      int *frags)
{
    uint32_t blk, entries, count, i, j, total = 0;
    uint32_t addrs[256], lens[256];
    uint8_t *buf;

    if (!tivo_s1_guest_r32(0x80114d10u + 0x14u, &blk) ||
        !tivo_s1_guest_r32(blk + 4u, &entries) ||
        !tivo_s1_guest_r32(blk + 8u, &count) ||
        count == 0 || count > 256 || entries == 0) {
        return 0;
    }
    for (i = 0; i < count; i++) {
        uint32_t w1;

        if (!tivo_s1_guest_r32(entries + 8u * i, &addrs[i]) ||
            !tivo_s1_guest_r32(entries + 8u * i + 4u, &w1) ||
            addrs[i] == 0) {
            return 0;
        }
        lens[i] = w1 & 0x00ffffffu;
        if (lens[i] == 0 || (lens[i] & 1) ||
            (uint64_t)lba * 512 + total + lens[i] > s->total_sectors * 512) {
            return 0;
        }
        total += lens[i];
    }
    total = 0;
    for (i = 0; i < count; i++) {
        buf = g_malloc(lens[i]);
        if (!write) {
            if (blk_pread(s->blk, (int64_t)lba * 512 + total,
                          buf, lens[i]) < 0) {
                g_free(buf);
                return 0;
            }
            for (j = 0; j < lens[i]; j += 2) {
                uint8_t t = buf[j];
                buf[j] = buf[j + 1];
                buf[j + 1] = t;
            }
            cpu_physical_memory_write(addrs[i], buf, lens[i]);
        } else {
            cpu_physical_memory_read(addrs[i], buf, lens[i]);
            for (j = 0; j < lens[i]; j += 2) {
                uint8_t t = buf[j];
                buf[j] = buf[j + 1];
                buf[j + 1] = t;
            }
            if (blk_pwrite(s->blk, (int64_t)lba * 512 + total,
                           buf, lens[i], 0) < 0) {
                g_free(buf);
                return 0;
            }
        }
        g_free(buf);
        total += lens[i];
    }
    *frags = (int)count;
    qemu_log_mask(LOG_UNIMP,
                  "tivo-s1: ide dma chain LBA %u frags %u bytes %u\n",
                  lba, count, total);
    return total;
}

static void tivo_s1_ide_dma(TivoS1Ide *s, bool write)
{
    TivoS1Media *m = tivo_media;
    uint32_t lba = tivo_s1_ide_lba(s);
    uint32_t len = 0;
    int frags = 0;

    if (!m) {
        return;
    }
    m->dma_phase = 0;
    m->dma_next_left = 0;
    m->dma_pending = 0;
    if (m->dma_timer) {
        timer_del(m->dma_timer);
    }
    len = tivo_s1_ide_dma_chain(s, lba, write, &frags);
    if (len == 0) {
        uint32_t i;
        uint8_t *buf;

        len = m->dma_ctrl & 0x00ffffff;
        if (!s->blk || len == 0 || (len & 1) ||
            (uint64_t)lba * 512 + len > s->total_sectors * 512) {
            s->error = 0x04;
            s->status = TIVO_S1_IDE_SR_ERR | TIVO_S1_IDE_SR_DRDY;
            qemu_log_mask(LOG_UNIMP,
                          "tivo-s1: ide dma %s LBA %u len %u failed\n",
                          write ? "write" : "read", lba, len);
            return;
        }
        buf = g_malloc(len);
        if (!write) {
            if (blk_pread(s->blk, (int64_t)lba * 512, buf, len) < 0) {
                g_free(buf);
                s->error = 0x04;
                s->status = TIVO_S1_IDE_SR_ERR | TIVO_S1_IDE_SR_DRDY;
                return;
            }
            for (i = 0; i < len; i += 2) {
                uint8_t t = buf[i];
                buf[i] = buf[i + 1];
                buf[i + 1] = t;
            }
            cpu_physical_memory_write(m->dma_addr, buf, len);
        } else {
            cpu_physical_memory_read(m->dma_addr, buf, len);
            for (i = 0; i < len; i += 2) {
                uint8_t t = buf[i];
                buf[i] = buf[i + 1];
                buf[i + 1] = t;
            }
            if (blk_pwrite(s->blk, (int64_t)lba * 512, buf, len, 0) < 0) {
                g_free(buf);
                s->error = 0x04;
                s->status = TIVO_S1_IDE_SR_ERR | TIVO_S1_IDE_SR_DRDY;
                return;
            }
        }
        g_free(buf);
        frags = 1;
    }
    s->status = TIVO_S1_IDE_SR_DRDY | TIVO_S1_IDE_SR_DSC;
    m->dma_phase = 1;
    m->dma_next_left = (frags > 0) ? (uint32_t)(frags - 1) : 0;
    qemu_log_mask(LOG_UNIMP,
                  "tivo-s1: ide dma %s LBA %u len %u addr %08x frags %d "
                  "mask %08x ctrl %08x\n",
                  write ? "write" : "read", lba, len, m->dma_addr, frags,
                  m->mask, m->dma_ctrl);
    tivo_s1_dma_schedule(m, 0x1000u);
}

static void tivo_s1_ide_command(TivoS1Ide *s, uint8_t cmd)
{
    uint32_t lba;
    uint8_t buf[512];
    int i;

    s->cmd = cmd;
    s->error = 0;
    s->data_pos = s->data_len = 0;
    s->writing = false;

    switch (cmd) {
    case 0x08:                      /* DEVICE RESET */
        tivo_s1_ide_reset(s);
        break;
    case 0x10:                      /* RECALIBRATE */
    case 0x91:                      /* INITIALIZE DEVICE PARAMETERS */
        s->status = TIVO_S1_IDE_SR_DRDY | TIVO_S1_IDE_SR_DSC;
        if (tivo_media && tivo_media->kernel_irq) {
            tivo_s1_media_raise(0x80000000u);
        }
        break;
    case 0xEC:                      /* IDENTIFY DEVICE */
        tivo_s1_ide_identify(s);
        s->status = TIVO_S1_IDE_SR_DRDY | TIVO_S1_IDE_SR_DSC |
                    TIVO_S1_IDE_SR_DRQ;
        qemu_log_mask(LOG_UNIMP, "tivo-s1: ide identify (%d sectors)\n",
                      (int)s->total_sectors);
        if (tivo_media && tivo_media->kernel_irq) {
            tivo_s1_media_raise(0x80000000u);
        }
        break;
    case 0x20:                      /* READ SECTORS */
        lba = tivo_s1_ide_lba(s);
        if (!s->blk || lba >= s->total_sectors ||
            blk_pread(s->blk, (int64_t)lba * 512, buf, 512) < 0) {
            s->error = 0x10;        /* ID not found */
            s->status = TIVO_S1_IDE_SR_ERR | TIVO_S1_IDE_SR_DRDY;
            qemu_log_mask(LOG_UNIMP, "tivo-s1: ide read LBA %u failed\n",
                          lba);
            if (tivo_media && tivo_media->kernel_irq) {
                tivo_s1_media_raise(0x80000000u);
            }
            break;
        }
        for (i = 0; i < 256; i++) {
            s->data[i] = (uint16_t)buf[2 * i] |
                         ((uint16_t)buf[2 * i + 1] << 8);
        }
        s->data_len = 256;
        s->data_pos = 0;
        s->pio_lba = lba;
        s->pio_remaining = s->count ? s->count : 256;
        s->status = TIVO_S1_IDE_SR_DRDY | TIVO_S1_IDE_SR_DSC |
                    TIVO_S1_IDE_SR_DRQ;
        if (tivo_media && lba >= 61956416u && lba < 61962816u) {
            tivo_media->vmpeg_log = true;
        }
        qemu_log_mask(LOG_UNIMP, "tivo-s1: ide read LBA %u\n", lba);
        if (tivo_media && tivo_media->kernel_irq) {
            tivo_s1_media_raise(0x80000000u);
        }
        break;
    case 0xc8:                      /* READ DMA */
        tivo_s1_ide_dma(s, false);
        break;
    case 0xca:                      /* WRITE DMA */
        tivo_s1_ide_dma(s, true);
        break;
    case 0xe7:                      /* FLUSH CACHE */
    case 0xea:                      /* FLUSH CACHE EXT */
        s->status = TIVO_S1_IDE_SR_DRDY | TIVO_S1_IDE_SR_DSC;
        qemu_log_mask(LOG_UNIMP, "tivo-s1: ide flush cache\n");
        if (tivo_media && tivo_media->kernel_irq) {
            tivo_s1_media_raise(0x80000000u);
        }
        break;
    case 0x30:                      /* WRITE SECTORS */
        lba = tivo_s1_ide_lba(s);
        if (!s->blk || lba >= s->total_sectors) {
            s->error = 0x10;
            s->status = TIVO_S1_IDE_SR_ERR | TIVO_S1_IDE_SR_DRDY;
            if (tivo_media && tivo_media->kernel_irq) {
                tivo_s1_media_raise(0x80000000u);
            }
            break;
        }
        s->write_lba = lba;
        s->writing = true;
        s->pio_fixup = false;
        s->pio_fixup_bhs = 0;
        s->pio_write_sectors = 0;
        s->pio_sectors_done = 0;
        s->pio_rq = 0;
        s->data_len = 256;
        s->data_pos = 0;
        s->pio_remaining = s->count ? s->count : 256;
        if (s->pio_remaining > 1) {
            tivo_s1_ide_prepare_pio_write(s, lba);
        }
        s->status = TIVO_S1_IDE_SR_DRDY | TIVO_S1_IDE_SR_DSC |
                    TIVO_S1_IDE_SR_DRQ;
        qemu_log_mask(LOG_UNIMP, "tivo-s1: ide write LBA %u\n", lba);
        /* Do not raise a command-start IRQ: the kernel's write_intr is
         * armed only for a completed sector. */
        break;
    default:
        s->error = 0x04;            /* aborted command */
        s->status = TIVO_S1_IDE_SR_ERR | TIVO_S1_IDE_SR_DRDY;
        qemu_log_mask(LOG_UNIMP, "tivo-s1: ide command 0x%02x unsupported\n",
                      cmd);
        if (tivo_media && tivo_media->kernel_irq) {
            tivo_s1_media_raise(0x80000000u);
        }
        break;
    }
}

static uint64_t tivo_s1_ide_read(void *opaque, hwaddr addr, unsigned size)
{
    TivoS1Ide *s = opaque;

    switch (addr) {
    case TIVO_S1_IDE_DATA:
        if (s->data_pos < s->data_len && !s->writing) {
            uint16_t w = s->data[s->data_pos++];
            if (s->data_pos >= s->data_len) {
                if (s->cmd == 0x20 && --s->pio_remaining > 0) {
                    uint8_t buf[512];
                    int i;
                    s->pio_lba++;
                    if (s->blk &&
                        blk_pread(s->blk, (int64_t)s->pio_lba * 512,
                                  buf, 512) >= 0) {
                        for (i = 0; i < 256; i++) {
                            s->data[i] = (uint16_t)buf[2 * i] |
                                         ((uint16_t)buf[2 * i + 1] << 8);
                        }
                        s->data_len = 256;
                        s->data_pos = 0;
                        s->status = TIVO_S1_IDE_SR_DRDY |
                                    TIVO_S1_IDE_SR_DSC |
                                    TIVO_S1_IDE_SR_DRQ;
                    } else {
                        s->error = 0x10;
                        s->status = TIVO_S1_IDE_SR_ERR |
                                    TIVO_S1_IDE_SR_DRDY;
                    }
                    if (s->cmd == 0x20 && tivo_media &&
                        tivo_media->kernel_irq) {
                        tivo_s1_media_raise(0x80000000u);
                    }
                } else {
                    s->status = TIVO_S1_IDE_SR_DRDY | TIVO_S1_IDE_SR_DSC;
                    if ((s->cmd == 0x20 || s->cmd == 0xec) && tivo_media &&
                        tivo_media->kernel_irq) {
                        tivo_s1_media_raise(0x80000000u);
                    }
                }
            }
            return w;
        }
        return 0;
    case TIVO_S1_IDE_ERROR:
        return s->error;
    case TIVO_S1_IDE_COUNT:
        return s->count;
    case TIVO_S1_IDE_LBA0:
        return s->lba0;
    case TIVO_S1_IDE_LBA1:
        return s->lba1;
    case TIVO_S1_IDE_LBA2:
        return s->lba2;
    case TIVO_S1_IDE_DEVHEAD:
        return s->devhead;
    case TIVO_S1_IDE_STATUS:
    case TIVO_S1_IDE_ALT_STATUS:
        return s->status;
    default:
        return 0;
    }
}

static void tivo_s1_ide_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    TivoS1Ide *s = opaque;
    uint8_t v = val & 0xff;

    switch (addr) {
    case TIVO_S1_IDE_DATA:
        if (s->writing && s->data_pos < 256) {
            /* Raw disk bytes are the little-endian pair of the word. */
            s->data[s->data_pos] = (uint16_t)val;
            s->data_pos++;
            if (s->data_pos >= 256) {
                uint8_t buf[512];
                int i;
                if (s->pio_fixup) {
                    s->pio_sectors_done++;
                    if (s->pio_remaining > 0) {
                        s->pio_remaining--;
                    }
                    if (s->pio_sectors_done >= s->pio_fixup_bhs) {
                        /* The last buffer head is now complete; the
                         * request has one sector left, DRQ is clear. */
                        tivo_s1_guest_w32(s->pio_rq + 0x14u, 1);
                        tivo_s1_guest_w32(s->pio_rq + 0x18u, 1);
                        s->status = TIVO_S1_IDE_SR_DRDY |
                                    TIVO_S1_IDE_SR_DSC;
                        s->writing = false;
                        s->pio_fixup = false;
                    } else {
                        s->status = TIVO_S1_IDE_SR_DRDY |
                                    TIVO_S1_IDE_SR_DSC |
                                    TIVO_S1_IDE_SR_DRQ;
                        s->data_pos = 0;
                    }
                    if (tivo_media && tivo_media->kernel_irq) {
                        tivo_s1_media_raise(0x80000000u);
                    }
                    break;
                }
                for (i = 0; i < 256; i++) {
                    buf[2 * i] = s->data[i] & 0xff;
                    buf[2 * i + 1] = s->data[i] >> 8;
                }
                if (blk_pwrite(s->blk, (int64_t)s->write_lba * 512,
                               buf, 512, 0) < 0) {
                    s->error = 0x04;
                    s->status = TIVO_S1_IDE_SR_ERR | TIVO_S1_IDE_SR_DRDY;
                    s->writing = false;
                } else {
                    s->write_lba++;
                    if (s->pio_remaining > 0) {
                        s->pio_remaining--;
                    }
                    if (s->pio_remaining > 0) {
                        s->status = TIVO_S1_IDE_SR_DRDY |
                                    TIVO_S1_IDE_SR_DSC |
                                    TIVO_S1_IDE_SR_DRQ;
                        s->data_pos = 0;
                        if (tivo_media && tivo_media->kernel_irq) {
                            tivo_s1_media_raise(0x80000000u);
                        }
                    } else {
                        s->status = TIVO_S1_IDE_SR_DRDY |
                                    TIVO_S1_IDE_SR_DSC;
                        s->writing = false;
                        if (tivo_media && tivo_media->kernel_irq) {
                            tivo_s1_media_raise(0x80000000u);
                        }
                    }
                }
            }
        }
        break;
    case TIVO_S1_IDE_FEATURES:
        s->features = v;
        break;
    case TIVO_S1_IDE_COUNT:
        s->count = v;
        break;
    case TIVO_S1_IDE_LBA0:
        s->lba0 = v;
        break;
    case TIVO_S1_IDE_LBA1:
        s->lba1 = v;
        break;
    case TIVO_S1_IDE_LBA2:
        s->lba2 = v;
        break;
    case TIVO_S1_IDE_DEVHEAD:
        s->devhead = v;
        break;
    case TIVO_S1_IDE_COMMAND:
        tivo_s1_ide_command(s, v);
        break;
    case TIVO_S1_IDE_CTRL:
        s->ctrl = v;
        if (v & 0x04) {
            tivo_s1_ide_reset(s);
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps tivo_s1_ide_ops = {
    .read = tivo_s1_ide_read,
    .write = tivo_s1_ide_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void tivo_s1_ide_init(MemoryRegion *sysmem)
{
    TivoS1Ide *s = g_new0(TivoS1Ide, 1);
    MemoryRegion *mr = g_new(MemoryRegion, 1);
    DriveInfo *dinfo;

    s->status = TIVO_S1_IDE_SR_DRDY | TIVO_S1_IDE_SR_DSC;

    s->blk = blk_by_name("tivo-disk");
    if (!s->blk) {
        dinfo = drive_get(IF_IDE, 0, 0);
        if (dinfo) {
            s->blk = blk_by_legacy_dinfo(dinfo);
        }
    }
    if (s->blk) {
        int64_t len;

        blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_ALL, &error_fatal);
        len = blk_getlength(s->blk);
        if (len > 0) {
            s->total_sectors = len / 512;
        }
        qemu_log_mask(LOG_UNIMP, "tivo-s1: IDE disk '%s' %" PRId64
                      " bytes (%" PRIu64 " sectors)\n",
                      blk_name(s->blk), len, s->total_sectors);
    } else {
        error_report("tivo-s1: no IDE disk; attach one with "
                     "-drive if=none,id=tivo-disk,format=raw,file=IMAGE");
    }

    memory_region_init_io(mr, NULL, &tivo_s1_ide_ops, s, "tivo-s1.ide",
                          TIVO_S1_IDE_SIZE);
    memory_region_add_subregion_overlap(sysmem, TIVO_S1_IDE_BASE, mr, 2);
    {
        MemoryRegion *alias = g_new(MemoryRegion, 1);
        memory_region_init_alias(alias, NULL, "tivo-s1.ide.alias", mr, 0,
                                 TIVO_S1_IDE_SIZE);
        memory_region_add_subregion_overlap(sysmem,
                                            TIVO_S1_IDE_BASE + TIVO_S1_ADDR_OFFSET,
                                            alias, 2);
    }
    {
        MemoryRegion *alias = g_new(MemoryRegion, 1);
        memory_region_init_alias(alias, NULL, "tivo-s1.ide.combo", mr, 0,
                                 TIVO_S1_IDE_SIZE);
        memory_region_add_subregion_overlap(sysmem, 0x79800400ULL, alias, 2);
        alias = g_new(MemoryRegion, 1);
        memory_region_init_alias(alias, NULL, "tivo-s1.ide.combo-hi", mr, 0,
                                 TIVO_S1_IDE_SIZE);
        memory_region_add_subregion_overlap(sysmem, 0xf9800400ULL, alias, 2);
    }
}

/* ------------------------------------------------------------------------- */
/* Machine                                                                   */
/* ------------------------------------------------------------------------- */

static void tivo_s1_init(MachineState *machine)
{
    PowerPCCPU *cpu;
    CPUPPCState *env;
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *prom, *dev, *ram_alias;
    TivoS1Media *dev_state;
    clk_setup_t cpu_clk = { 0 }, tb_clk = { 0 };
    const char *prom_name = machine->firmware ?: "tivo_s1_prom.bin";
    char *filename;
    int64_t image_size;
    ssize_t loaded;

    cpu = ppc4xx_init(POWERPC_CPU_TYPE_NAME("403gcx"),
                      &cpu_clk, &tb_clk, TIVO_S1_CPU_FREQ_HZ);
    env = &cpu->env;

    /* FPGA interrupt/DMA state, shared with the IDE controller. */
    dev_state = g_new0(TivoS1Media, 1);
    dev_state->env = env;
    dev_state->board_ram_mb = (uint32_t)(machine->ram_size >> 20);
    dev_state->seen = g_malloc0(TIVO_S1_DEV_SIZE / 4);
    dev_state->i2c_regs[0x1f] = 0x42;   /* SAA7114 status: locked */
    memset(dev_state->irmicro_flash, 0xff, sizeof(dev_state->irmicro_flash));
    dev_state->dma_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                        tivo_s1_dma_complete, dev_state);
    dev_state->apg_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                        tivo_s1_apg_timer_cb, dev_state);
    dev_state->osd_ram = g_malloc0(TIVO_S1_OSD_RAM_SIZE);
    dev_state->fb = g_new0(uint32_t, TIVO_S1_SCREEN_W * TIVO_S1_SCREEN_H);
    qemu_mutex_init(&dev_state->fb_lock);
    dev_state->osd_dirty = true;
    dev_state->con = graphic_console_init(NULL, 0, &tivo_s1_gfx_ops,
                                         dev_state);
    {
        DisplaySurface *surface =
            qemu_create_displaysurface_from(TIVO_S1_SCREEN_W,
                                           TIVO_S1_SCREEN_H,
                                           PIXMAN_x8r8g8b8,
                                           TIVO_S1_SCREEN_W * 4,
                                           (uint8_t *)dev_state->fb);
        dpy_gfx_replace_surface(dev_state->con, surface);
    }
    tivo_media = dev_state;

    /* 403GCX on-chip peripherals: the stub DCR bank. */
    tivo_s1_dcr_init(env);

    /* SDRAM at 0.  Use "-m 32M" for the 32 MiB boards. */
    memory_region_add_subregion(sysmem, TIVO_S1_RAM_BASE, machine->ram);
    ram_alias = g_new(MemoryRegion, 1);
    memory_region_init_alias(ram_alias, NULL, "tivo-s1.ram.alias",
                             machine->ram, 0, machine->ram_size);
    memory_region_add_subregion(sysmem, TIVO_S1_RAM_ALIAS_BASE, ram_alias);

    /* TiVo FPGA register window at 0x7FD00000. */
    dev = g_new(MemoryRegion, 1);
    memory_region_init_io(dev, NULL, &tivo_s1_dev_ops, dev_state,
                          "tivo-s1.dev-stub", TIVO_S1_DEV_SIZE);
    memory_region_add_subregion(sysmem, TIVO_S1_DEV_BASE, dev);
    {
        MemoryRegion *alias = g_new(MemoryRegion, 1);
        hwaddr alias_base = TIVO_S1_DEV_BASE + TIVO_S1_ADDR_OFFSET;
        hwaddr alias_size = TIVO_S1_PROM_BASE - alias_base;
        memory_region_init_alias(alias, NULL, "tivo-s1.dev-stub.alias",
                                 dev, 0, alias_size);
        memory_region_add_subregion(sysmem, alias_base, alias);
    }
    {
        /* Combo-box boards decode the FPGA at 0x79800000. */
        MemoryRegion *alias = g_new(MemoryRegion, 1);
        memory_region_init_alias(alias, NULL, "tivo-s1.dev-stub.combo",
                                 dev, 0, TIVO_S1_DEV_SIZE);
        memory_region_add_subregion(sysmem, 0x78b00000ULL, alias);
        alias = g_new(MemoryRegion, 1);
        memory_region_init_alias(alias, NULL, "tivo-s1.dev-stub.combo-hi",
                                 dev, 0, TIVO_S1_DEV_SIZE);
        memory_region_add_subregion(sysmem, 0xf8b00000ULL, alias);
    }

    /* Console UARTs (EXAR 16C2550 style). */
    tivo_s1_uart_init(sysmem, TIVO_S1_UART1_BASE, "tivo-s1.uart1", 0);
    tivo_s1_uart_init(sysmem, TIVO_S1_UART2_BASE, "tivo-s1.uart2", -1);
    /* S403 serial controller used by ttyS0. */
    tivo_s1_s403_init(sysmem);

    /* TiVo FPGA IDE controller (uses -drive if=none,id=tivo-disk). */
    tivo_s1_ide_init(sysmem);

    /* Boot PROM at the top of the address space. */
    prom = g_new(MemoryRegion, 1);
    memory_region_init_rom(prom, NULL, "tivo-s1.prom",
                           TIVO_S1_PROM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, TIVO_S1_PROM_BASE, prom);

    filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, prom_name);
    if (!filename) {
        error_report("tivo-s1: boot PROM image '%s' not found; "
                     "pass one with -bios FILE", prom_name);
        exit(EXIT_FAILURE);
    }
    image_size = get_image_size(filename);
    if (image_size < 0 || image_size > TIVO_S1_PROM_SIZE) {
        error_report("tivo-s1: boot PROM image '%s' must be smaller than "
                     "%u bytes", prom_name, (unsigned)TIVO_S1_PROM_SIZE);
        exit(EXIT_FAILURE);
    }
    /*
     * The 403GCX fetches its first instruction from 0xFFFFFFFC.  A full-size
     * dump is loaded at the start of the PROM; a shorter image is placed so
     * that its last bytes sit at the top of the address space.
     */
    loaded = load_image_size(filename,
                             memory_region_get_ram_ptr(prom) +
                             (TIVO_S1_PROM_SIZE - image_size),
                             image_size);
    if (loaded < 0) {
        error_report("tivo-s1: could not load boot PROM image '%s'",
                     prom_name);
        exit(EXIT_FAILURE);
    }
    g_free(filename);

    tivo_s1_win_init(dev_state);

    /*
     * TODO, in the order of the milestones in PLAN.md:
     *   - TiVo "Media Switch" ASIC and the boot flash interface
     *   - IDE controller and hard disk (MFS partitions)
     *   - 403GCX serial port (console) and external interrupts
     *   - MPEG encoder/decoder chips and the video/audio front end
     */
}

static void tivo_s1_machine_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "TiVo Series 1 (PowerPC 403GCX, starter skeleton)";
    mc->init = tivo_s1_init;
    mc->default_cpu_type = POWERPC_CPU_TYPE_NAME("403gcx");
    mc->default_ram_size = 16 * MiB;
    mc->default_ram_id = "tivo-s1.ram";
}

static const TypeInfo tivo_s1_machine_type = {
    .name = MACHINE_TYPE_NAME("tivo-s1"),
    .parent = TYPE_MACHINE,
    .class_init = tivo_s1_machine_class_init,
};

static void tivo_s1_machine_register_types(void)
{
    type_register_static(&tivo_s1_machine_type);
}

type_init(tivo_s1_machine_register_types)

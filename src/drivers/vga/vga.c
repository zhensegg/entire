#include "vga.h"
#include "../../kernel/task.h"
#include "../../kernel/kernel.h"
#include "../../kernel/gfx/fb.h"
#include "../../kernel/gfx/font_jbm.h"

static int cursor_x = 0;
static int cursor_y = 0;
static char* vga_buffer = (char*)VGA_MEMORY;
static unsigned char current_color = 0x07;

static int fb_mode = 0;
static int fb_cols = 0;
static int fb_rows = 0;
// Shadow text buffer for the framebuffer console (char + attr per cell).
#define FB_MAX_COLS 320
#define FB_MAX_ROWS 90
static char fb_shadow[FB_MAX_ROWS][FB_MAX_COLS];
static unsigned char fb_attr[FB_MAX_ROWS][FB_MAX_COLS];
static int fb_cursor_drawn = 0;
static int fb_cursor_x = 0, fb_cursor_y = 0;

#define FB_MARGIN_X 8
#define FB_MARGIN_Y 8

static const unsigned int palette[16] = {
    0x3A3F4B, // 0 black -> dark gray visible on bg
    0xE06C75, // 1 red
    0x98C379, // 2 green
    0xE5C07B, // 3 yellow
    0x61AFEF, // 4 blue
    0xC678DD, // 5 magenta
    0x56B6C2, // 6 cyan
    0xC8CDD8, // 7 white / light gray (default 0x07)
    0x5C6370, // 8 bright black
    0xFF7B86, // 9 bright red
    0xB5E890, // 10 bright green
    0xFFD68A, // 11 bright yellow
    0x7EC8FF, // 12 bright blue
    0xE29CFF, // 13 bright magenta
    0x7ADCE6, // 14 bright cyan
    0xFFFFFF  // 15 bright white
};
#define FB_BG 0x101216

static unsigned int color_to_rgb(unsigned char col) {
    unsigned int idx = col & 0x0F;
    if (idx >= 16) idx = 7;
    return palette[idx];
}

static void fb_draw_cell(int col, int row) {
    if (!fb_mode) return;
    if (col < 0 || col >= fb_cols || row < 0 || row >= fb_rows) return;
    char ch = fb_shadow[row][col];
    unsigned char attr = fb_attr[row][col];
    unsigned int fg = color_to_rgb(attr);
    unsigned int bg = FB_BG;
    int px = FB_MARGIN_X + col * FONT_GLYPH_W;
    int py = FB_MARGIN_Y + row * FONT_GLYPH_H;
    fb_fill_rect(px, py, FONT_GLYPH_W, FONT_GLYPH_H, bg);
    if (ch < 32 || ch > 126) return;
    const unsigned char (*glyph)[FONT_GLYPH_W] = font_jbm[ch - 32];
    unsigned int* fb = fb_virt();
    unsigned int pitch_dw = fb_pitch() / 4;
    for (int y = 0; y < FONT_GLYPH_H; y++) {
        for (int x = 0; x < FONT_GLYPH_W; x++) {
            unsigned char alpha = glyph[y][x];
            if (alpha == 0) continue;
            unsigned int* p = fb + (py + y) * pitch_dw + (px + x);
            if (alpha == 255) {
                *p = fg;
            } else {
                unsigned int bgc = bg;
                unsigned int r = ((fg >> 16 & 0xFF) * alpha + (bgc >> 16 & 0xFF) * (255 - alpha)) / 255;
                unsigned int g = ((fg >> 8 & 0xFF) * alpha + (bgc >> 8 & 0xFF) * (255 - alpha)) / 255;
                unsigned int b = ((fg & 0xFF) * alpha + (bgc & 0xFF) * (255 - alpha)) / 255;
                *p = (r << 16) | (g << 8) | b;
            }
        }
    }
}

static void fb_erase_cursor(void) {
    if (!fb_mode || !fb_cursor_drawn) return;
    fb_draw_cell(fb_cursor_x, fb_cursor_y);
    fb_cursor_drawn = 0;
}

static void fb_draw_cursor(void) {
    if (!fb_mode) return;
    if (cursor_x < 0 || cursor_x >= fb_cols || cursor_y < 0 || cursor_y >= fb_rows) return;
    int px = FB_MARGIN_X + cursor_x * FONT_GLYPH_W;
    int py = FB_MARGIN_Y + cursor_y * FONT_GLYPH_H;
    char ch = fb_shadow[cursor_y][cursor_x];
    unsigned char attr = fb_attr[cursor_y][cursor_x];
    unsigned int fg = color_to_rgb(attr);
    unsigned int bg = FB_BG;
    // Block cursor: inverted cell so '_' and cursor are distinct.
    fb_fill_rect(px, py, FONT_GLYPH_W, FONT_GLYPH_H, fg);
    if (ch >= 32 && ch <= 126) {
        const unsigned char (*glyph)[FONT_GLYPH_W] = font_jbm[ch - 32];
        unsigned int* fb = fb_virt();
        unsigned int pitch_dw = fb_pitch() / 4;
        for (int y = 0; y < FONT_GLYPH_H; y++) {
            for (int x = 0; x < FONT_GLYPH_W; x++) {
                unsigned char alpha = glyph[y][x];
                if (alpha == 0) continue;
                unsigned int* p = fb + (py + y) * pitch_dw + (px + x);
                if (alpha == 255) {
                    *p = bg;
                } else {
                    unsigned int r = ((bg >> 16 & 0xFF) * alpha + (fg >> 16 & 0xFF) * (255 - alpha)) / 255;
                    unsigned int g = ((bg >> 8 & 0xFF) * alpha + (fg >> 8 & 0xFF) * (255 - alpha)) / 255;
                    unsigned int b = ((bg & 0xFF) * alpha + (fg & 0xFF) * (255 - alpha)) / 255;
                    *p = (r << 16) | (g << 8) | b;
                }
            }
        }
    }
    fb_cursor_drawn = 1;
    fb_cursor_x = cursor_x;
    fb_cursor_y = cursor_y;
}

static void fb_scroll(void) {
    if (!fb_mode) return;
    // Move shadow up
    for (int y = 0; y < fb_rows - 1; y++) {
        for (int x = 0; x < fb_cols; x++) {
            fb_shadow[y][x] = fb_shadow[y + 1][x];
            fb_attr[y][x] = fb_attr[y + 1][x];
        }
    }
    for (int x = 0; x < fb_cols; x++) {
        fb_shadow[fb_rows - 1][x] = ' ';
        fb_attr[fb_rows - 1][x] = current_color;
    }
    // Scroll the text area only (keep margins as background).
    {
        extern void* memmove(void* dest, const void* src, size_t n);
        unsigned int pitch = fb_pitch();
        unsigned char* base = (unsigned char*)fb_virt();
        unsigned int text_w_bytes = fb_cols * FONT_GLYPH_W * 4;
        for (int row = 0; row < fb_rows - 1; row++) {
            for (int line = 0; line < FONT_GLYPH_H; line++) {
                unsigned char* dst = base + (FB_MARGIN_Y + row * FONT_GLYPH_H + line) * pitch + FB_MARGIN_X * 4;
                unsigned char* src = base + (FB_MARGIN_Y + (row + 1) * FONT_GLYPH_H + line) * pitch + FB_MARGIN_X * 4;
                memmove(dst, src, text_w_bytes);
            }
        }
        // Clear last row's text area.
        for (int line = 0; line < FONT_GLYPH_H; line++) {
            unsigned int* dst = (unsigned int*)(base + (FB_MARGIN_Y + (fb_rows - 1) * FONT_GLYPH_H + line) * pitch + FB_MARGIN_X * 4);
            for (int x = 0; x < fb_cols * FONT_GLYPH_W; x++) dst[x] = FB_BG;
        }
    }
}

void vga_init(void) {
    cursor_x = 0;
    cursor_y = 0;
    vga_buffer = (char*)VGA_MEMORY;
    fb_mode = 0;
    vga_clear();
}

void vga_clear(void) {
    if (fb_mode) {
        fb_erase_cursor();
        for (int y = 0; y < fb_rows; y++) {
            for (int x = 0; x < fb_cols; x++) {
                fb_shadow[y][x] = ' ';
                fb_attr[y][x] = current_color;
            }
        }
        fb_clear(FB_BG);
        cursor_x = 0;
        cursor_y = 0;
        fb_draw_cursor();
        return;
    }
    for (int i = 0; i < VGA_WIDTH * VGA_HEIGHT * 2; i += 2) {
        vga_buffer[i] = ' ';
        vga_buffer[i + 1] = current_color;
    }
    cursor_x = 0;
    cursor_y = 0;
    vga_update_cursor();
}

void vga_update_cursor(void) {
    if (fb_mode) {
        // Hardware cursor is emulated as an underline; actual position
        // is updated lazily by vga_putchar / vga_set_cursor.
        return;
    }
    unsigned short pos = cursor_y * VGA_WIDTH + cursor_x;
    outb(0x3D4, 0x0F);
    outb(0x3D5, (unsigned char)(pos & 0xFF));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (unsigned char)((pos >> 8) & 0xFF));
}

void vga_set_cursor(int x, int y) {
    if (fb_mode) {
        fb_erase_cursor();
        if (x < 0) x = 0;
        if (x >= fb_cols) x = fb_cols - 1;
        if (y < 0) y = 0;
        if (y >= fb_rows) y = fb_rows - 1;
        cursor_x = x;
        cursor_y = y;
        fb_draw_cursor();
        return;
    }
    if (x < 0) x = 0;
    if (x >= VGA_WIDTH) x = VGA_WIDTH - 1;
    if (y < 0) y = 0;
    if (y >= VGA_HEIGHT) y = VGA_HEIGHT - 1;
    cursor_x = x;
    cursor_y = y;
    vga_update_cursor();
}

int vga_get_cursor_x(void) {
    return cursor_x;
}

int vga_get_cursor_y(void) {
    return cursor_y;
}

void vga_putchar(char c) {
    if (fb_mode) {
        fb_erase_cursor();
        int cols = fb_cols;
        int rows = fb_rows;
        if (c == '\n') {
            cursor_x = 0;
            cursor_y++;
        } else if (c == '\b') {
            if (cursor_x > 0) {
                cursor_x--;
                fb_shadow[cursor_y][cursor_x] = ' ';
                fb_attr[cursor_y][cursor_x] = current_color;
                fb_draw_cell(cursor_x, cursor_y);
            }
        } else if (c == '\t') {
            int nx = (cursor_x + 4) & ~3;
            while (cursor_x < nx && cursor_x < cols) {
                fb_shadow[cursor_y][cursor_x] = ' ';
                fb_attr[cursor_y][cursor_x] = current_color;
                fb_draw_cell(cursor_x, cursor_y);
                cursor_x++;
            }
        } else {
            if (cursor_x < cols && cursor_y < rows) {
                fb_shadow[cursor_y][cursor_x] = c;
                fb_attr[cursor_y][cursor_x] = current_color;
                fb_draw_cell(cursor_x, cursor_y);
                cursor_x++;
            }
        }

        if (cursor_x >= cols) {
            cursor_x = 0;
            cursor_y++;
        }

        if (cursor_y >= rows) {
            fb_scroll();
            cursor_y = rows - 1;
        }

        fb_draw_cursor();
        return;
    }

    // Text mode path
    if (c == '\n') {
        cursor_x = 0;
        cursor_y++;
    } else if (c == '\b') {
        if (cursor_x > 0) {
            cursor_x--;
            int pos = (cursor_y * VGA_WIDTH + cursor_x) * 2;
            vga_buffer[pos] = ' ';
            vga_buffer[pos + 1] = current_color;
        }
    } else if (c == '\t') {
        cursor_x = (cursor_x + 4) & ~3;
    } else {
        int pos = (cursor_y * VGA_WIDTH + cursor_x) * 2;
        vga_buffer[pos] = c;
        vga_buffer[pos + 1] = current_color;
        cursor_x++;
    }
    
    if (cursor_x >= VGA_WIDTH) {
        cursor_x = 0;
        cursor_y++;
    }
    
    if (cursor_y >= VGA_HEIGHT) {
        for (int y = 0; y < VGA_HEIGHT - 1; y++) {
            for (int x = 0; x < VGA_WIDTH; x++) {
                int src = ((y + 1) * VGA_WIDTH + x) * 2;
                int dst = (y * VGA_WIDTH + x) * 2;
                vga_buffer[dst] = vga_buffer[src];
                vga_buffer[dst + 1] = vga_buffer[src + 1];
            }
        }
        for (int x = 0; x < VGA_WIDTH; x++) {
            int pos = ((VGA_HEIGHT - 1) * VGA_WIDTH + x) * 2;
            vga_buffer[pos] = ' ';
            vga_buffer[pos + 1] = current_color;
        }
        cursor_y = VGA_HEIGHT - 1;
    }
    
    vga_update_cursor();
}

int vga_try_print(const char* str) {
    // Writers share cursor state, escape processing and the shadow buffer.
    // The uring poller cannot wait for a preempted printer.
    static int printing;
    if (__sync_lock_test_and_set(&printing, 1)) return 0;
    while (*str) {
        if (*str == '\033' && *(str+1) == '[') {
            str += 2;
            int args[4] = {0, 0, 0, 0};
            int num_args = 0;
            
            while (1) {
                if (*str >= '0' && *str <= '9') {
                    args[num_args] = args[num_args] * 10 + (*str - '0');
                    str++;
                } else if (*str == ';') {
                    num_args++;
                    str++;
                    if (num_args >= 4) break;
                } else {
                    num_args++;
                    break;
                }
            }
            
            if (*str == 'm') {
                str++;
                int code = args[0];
                if (code == 0) current_color = 0x07;
                else if (code >= 30 && code <= 37) {
                    unsigned char colors[] = {0, 4, 2, 6, 1, 5, 3, 7};
                    current_color = (current_color & 0xF0) | colors[code - 30];
                } else if (code >= 90 && code <= 97) {
                    unsigned char colors[] = {8, 12, 10, 14, 9, 13, 11, 15};
                    current_color = (current_color & 0xF0) | colors[code - 90];
                }
                continue;
            } else if (*str == 'J') {
                str++;
                if (args[0] == 2) vga_clear();
                continue;
            } else if (*str == 'H' || *str == 'f') {
                str++;
                int y = (args[0] > 0) ? args[0] - 1 : 0;
                int x = (num_args >= 2 && args[1] > 0) ? args[1] - 1 : 0;
                vga_set_cursor(x, y);
                continue;
            } else if (*str == 'K') {
                str++;
                int mode = args[0];
                if (fb_mode) {
                    if (mode == 0) {
                        for (int cx = cursor_x; cx < fb_cols; cx++) {
                            fb_shadow[cursor_y][cx] = ' ';
                            fb_attr[cursor_y][cx] = current_color;
                            fb_draw_cell(cx, cursor_y);
                        }
                    } else if (mode == 2) {
                        for (int cx = 0; cx < fb_cols; cx++) {
                            fb_shadow[cursor_y][cx] = ' ';
                            fb_attr[cursor_y][cx] = current_color;
                            fb_draw_cell(cx, cursor_y);
                        }
                    }
                } else {
                    if (mode == 0) {
                        for (int cx = cursor_x; cx < VGA_WIDTH; cx++) {
                            int pos = (cursor_y * VGA_WIDTH + cx) * 2;
                            vga_buffer[pos] = ' ';
                            vga_buffer[pos + 1] = current_color;
                        }
                    } else if (mode == 2) {
                        for (int cx = 0; cx < VGA_WIDTH; cx++) {
                            int pos = (cursor_y * VGA_WIDTH + cx) * 2;
                            vga_buffer[pos] = ' ';
                            vga_buffer[pos + 1] = current_color;
                        }
                    }
                }
                continue;
            } else {
                if (*str >= '@' && *str <= '~') str++;
                continue;
            }
        }
        vga_putchar(*str++);
    }
    __sync_lock_release(&printing);
    return 1;
}

void vga_print(const char* str) {
    while (!vga_try_print(str)) yield();
}

void vga_printf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    
    const char* p = format;
    while (*p) {
        if (*p == '%' && *(p + 1)) {
            p++;
            switch (*p) {
                case 'd': {
                    int val = va_arg(args, int);
                    int i = 0;
                    if (val < 0) {
                        vga_putchar('-');
                        val = -val;
                    }
                    if (val == 0) {
                        vga_putchar('0');
                    } else {
                        char tmp[32];
                        while (val > 0) {
                            tmp[i++] = '0' + (val % 10);
                            val /= 10;
                        }
                        while (i > 0) {
                            vga_putchar(tmp[--i]);
                        }
                    }
                    break;
                }
                case 's': {
                    const char* s = va_arg(args, const char*);
                    vga_print(s);
                    break;
                }
                case 'c': {
                    char c = (char)va_arg(args, int);
                    vga_putchar(c);
                    break;
                }
                case 'x': {
                    unsigned int val = va_arg(args, unsigned int);
                    char buf[16];
                    int i = 0;
                    if (val == 0) {
                        vga_print("0x0");
                    } else {
                        vga_print("0x");
                        while (val > 0) {
                            int digit = val & 0xF;
                            buf[i++] = (digit < 10) ? ('0' + digit) : ('a' + digit - 10);
                            val >>= 4;
                        }
                        while (i > 0) {
                            vga_putchar(buf[--i]);
                        }
                    }
                    break;
                }
                default:
                    vga_putchar(*p);
                    break;
            }
        } else {
            vga_putchar(*p);
        }
        p++;
    }
    
    va_end(args);
}

void vga_enable_framebuffer(void) {
    if (!fb_is_active()) return;
    fb_mode = 1;
    fb_cols = (fb_width() - FB_MARGIN_X * 2) / FONT_GLYPH_W;
    fb_rows = (fb_height() - FB_MARGIN_Y * 2) / FONT_GLYPH_H;
    if (fb_cols > FB_MAX_COLS) fb_cols = FB_MAX_COLS;
    if (fb_rows > FB_MAX_ROWS) fb_rows = FB_MAX_ROWS;
    for (int y = 0; y < fb_rows; y++) {
        for (int x = 0; x < fb_cols; x++) {
            fb_shadow[y][x] = ' ';
            fb_attr[y][x] = current_color;
        }
    }
    cursor_x = 0;
    cursor_y = 0;
    fb_cursor_drawn = 0;
    fb_clear(FB_BG);
}

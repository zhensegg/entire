#include "../../lib/lib.h"
#include "../../lib/syscalls.h"

#define MAX_LINES 1000
#define MAX_COLS 80
#define SCREEN_ROWS 24

char text[MAX_LINES][MAX_COLS];
int num_lines = 1;
int cursor_x = 0;
int cursor_y = 0; 
int scroll_y = 0; 
char filename[256] = "untitled.txt";

void user_printf(const char* format, ...) {
    __builtin_va_list args;
    __builtin_va_start(args, format);
    char out_buf[1024];
    int count = 0;
    const char* p = format;
    while (*p) {
        if (*p == '%' && *(p+1) == 'd') {
            p += 2;
            int val = __builtin_va_arg(args, int);
            if (val == 0) { out_buf[count++] = '0'; continue; }
            if (val < 0) { out_buf[count++] = '-'; val = -val; }
            char tmp[16]; int i = 0;
            while (val > 0) { tmp[i++] = '0' + (val % 10); val /= 10; }
            while (i > 0) { out_buf[count++] = tmp[--i]; }
        } else if (*p == '%' && *(p+1) == 's') {
            p += 2;
            const char* s = __builtin_va_arg(args, const char*);
            if (!s) s = "(null)";
            while (*s) out_buf[count++] = *s++;
        } else {
            out_buf[count++] = *p++;
        }
        if (count >= 1000) {
            out_buf[count] = 0;
            print(out_buf);
            count = 0;
        }
    }
    if (count > 0) {
        out_buf[count] = 0;
        print(out_buf);
    }
    __builtin_va_end(args);
}

#define printf user_printf

void load_file(const char* path) {
    strcpy(filename, path);
    int fd = open(path);
    if (fd < 0) return; // new file
    
    char buf[1024];
    int bytes;
    num_lines = 1;
    cursor_x = 0;
    while ((bytes = read(fd, buf, sizeof(buf))) > 0) {
        for (int i = 0; i < bytes; i++) {
            if (buf[i] == '\n') {
                text[num_lines - 1][cursor_x] = '\0';
                num_lines++;
                cursor_x = 0;
                if (num_lines > MAX_LINES) break;
            } else if (buf[i] != '\r') {
                if (cursor_x < MAX_COLS - 1) {
                    text[num_lines - 1][cursor_x++] = buf[i];
                }
            }
        }
    }
    text[num_lines - 1][cursor_x] = '\0';
    close(fd);
    cursor_x = 0;
    cursor_y = 0;
}

void save_file() {
    unlink(filename);
    int fd = open(filename);
    if (fd < 0) {
        create_file(filename);
        fd = open(filename);
    }
    if (fd >= 0) {
        for (int i = 0; i < num_lines; i++) {
            write(fd, text[i], strlen(text[i]));
            if (i < num_lines - 1) {
                write(fd, "\n", 1);
            }
        }
        close(fd);
    }
}

void render_screen() {
    printf("\033[2J");
    for (int i = 0; i < SCREEN_ROWS; i++) {
        int row = scroll_y + i;
        printf("\033[%d;1H", i + 1);
        if (row < num_lines) {
            printf("%s", text[row]);
        }
    }
    
    printf("\033[25;1H"); 
    printf(" --- File: %s | ^O Save | ^X Exit | Line: %d --- ", filename, cursor_y + 1);
    
    printf("\033[%d;%dH", cursor_y - scroll_y + 1, cursor_x + 1);
}

int main(int argc, char** argv) {
    if (argc > 1) {
        load_file(argv[1]);
    } else {
        text[0][0] = '\0';
    }
    
    render_screen();
    
    while (1) {
        char c;
        if (read(0, &c, 1) > 0) {
            if (c == 24) { // Ctrl+X
                printf("\033[2J\033[1;1H");
                break;
            } else if (c == 15) { // Ctrl+O
                save_file();
            } else if (c == '\033') { // Escape sequence
                char seq[2];
                read(0, &seq[0], 1);
                if (seq[0] == '[') {
                    read(0, &seq[1], 1);
                    if (seq[1] == 'A') { // Up
                        if (cursor_y > 0) cursor_y--;
                    } else if (seq[1] == 'B') { // Down
                        if (cursor_y < num_lines - 1) cursor_y++;
                    } else if (seq[1] == 'C') { // Right
                        if (cursor_x < (int)strlen(text[cursor_y])) cursor_x++;
                    } else if (seq[1] == 'D') { // Left
                        if (cursor_x > 0) cursor_x--;
                    }
                    if (cursor_x > (int)strlen(text[cursor_y])) {
                        cursor_x = (int)strlen(text[cursor_y]);
                    }
                }
            } else if (c == '\b') {
                if (cursor_x > 0) {
                    int len = strlen(text[cursor_y]);
                    for (int i = cursor_x - 1; i < len; i++) {
                        text[cursor_y][i] = text[cursor_y][i + 1];
                    }
                    cursor_x--;
                } else if (cursor_y > 0) {
                    int prev_len = strlen(text[cursor_y - 1]);
                    int cur_len = strlen(text[cursor_y]);
                    if (prev_len + cur_len < MAX_COLS) {
                        strcat(text[cursor_y - 1], text[cursor_y]);
                        for (int i = cursor_y; i < num_lines - 1; i++) {
                            strcpy(text[i], text[i + 1]);
                        }
                        num_lines--;
                        cursor_y--;
                        cursor_x = prev_len;
                    }
                }
            } else if (c == '\n' || c == '\r') {
                if (num_lines < MAX_LINES) {
                    for (int i = num_lines; i > cursor_y; i--) {
                        strcpy(text[i], text[i - 1]);
                    }
                    strcpy(text[cursor_y + 1], &text[cursor_y][cursor_x]);
                    text[cursor_y][cursor_x] = '\0';
                    num_lines++;
                    cursor_y++;
                    cursor_x = 0;
                }
            } else if (c >= 32 && c <= 126) {
                int len = strlen(text[cursor_y]);
                if (len < MAX_COLS - 1) {
                    for (int i = len; i >= cursor_x; i--) {
                        text[cursor_y][i + 1] = text[cursor_y][i];
                    }
                    text[cursor_y][cursor_x] = c;
                    cursor_x++;
                }
            }
            
            // Adjust scroll
            if (cursor_y < scroll_y) scroll_y = cursor_y;
            if (cursor_y >= scroll_y + SCREEN_ROWS) scroll_y = cursor_y - SCREEN_ROWS + 1;
            
            render_screen();
        }
    }
    
    return 0;
}

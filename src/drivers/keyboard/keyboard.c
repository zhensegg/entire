
#include "keyboard.h"
#include "../../kernel/kernel.h"
#include "../../kernel/task.h"

#define KEY_BUFFER_SIZE 256


static const char keymap_lower[] = {
    0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
    '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
    0, 'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\',
    'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0, '*', 0, ' ', 0
};


static const char keymap_upper[] = {
    0, 27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
    '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
    0, 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0, '|',
    'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0, '*', 0, ' ', 0
};

static char key_buffer[KEY_BUFFER_SIZE];
static int key_read_pos = 0;
static int key_write_pos = 0;
static int shift_pressed = 0;
static int caps_lock = 0;
int ctrl_pressed = 0;
// Task currently blocked reading the console, so Ctrl+C reaches the
// foreground process instead of whichever task happens to be scheduled.
static struct task* fg_reader = NULL;


void keyboard_init(void) {
    key_read_pos = 0;
    key_write_pos = 0;
    shift_pressed = 0;
    caps_lock = 0;
}

// Called from assembly ISR
void keyboard_handler_main(void) {
    unsigned char status = inb(0x64);
    if (!(status & 1)) {
        outb(0x20, 0x20);
        return;
    }
    unsigned char scancode = inb(0x60);
    int pushed = 0; // Buffer received new bytes: blocked readers must wake up.
    
    // Handle key release (bit 7 set)
    if (scancode & 0x80) {
        unsigned char key = scancode & 0x7F;
        if (key == 0x2A || key == 0x36) {
            shift_pressed = 0;
        } else if (key == 0x1D) {
            extern int ctrl_pressed;
            ctrl_pressed = 0;
        }
    } else {
        if (scancode == 0x2A || scancode == 0x36) {
            shift_pressed = 1;
        } else if (scancode == 0x1D) {
            extern int ctrl_pressed;
            ctrl_pressed = 1;
        } else if (scancode == 0x3A) {
            caps_lock = !caps_lock;
        } else if (scancode == 0x48) { // Up
            key_buffer[key_write_pos] = '\033';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            key_buffer[key_write_pos] = '[';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            key_buffer[key_write_pos] = 'A';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            pushed = 1;
        } else if (scancode == 0x50) { // Down
            key_buffer[key_write_pos] = '\033';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            key_buffer[key_write_pos] = '[';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            key_buffer[key_write_pos] = 'B';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            pushed = 1;
        } else if (scancode == 0x4D) { // Right
            key_buffer[key_write_pos] = '\033';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            key_buffer[key_write_pos] = '[';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            key_buffer[key_write_pos] = 'C';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            pushed = 1;
        } else if (scancode == 0x4B) { // Left
            key_buffer[key_write_pos] = '\033';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            key_buffer[key_write_pos] = '[';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            key_buffer[key_write_pos] = 'D';
            key_write_pos = (key_write_pos + 1) % KEY_BUFFER_SIZE;
            pushed = 1;
        } else {
            char character = 0;
            if (scancode < sizeof(keymap_lower)) {
                if (shift_pressed ^ caps_lock) {
                    character = keymap_upper[scancode];
                } else {
                    character = keymap_lower[scancode];
                }
            }
            
            extern int ctrl_pressed;
            if (ctrl_pressed && character >= 'a' && character <= 'z') {
                character = character - 'a' + 1;
            } else if (ctrl_pressed && character >= 'A' && character <= 'Z') {
                character = character - 'A' + 1;
            }
            
            if (character == 3) { // Ctrl+C
                extern struct task* current_task;
                struct task* target = fg_reader;
                if (target && !task_is_alive(target)) target = NULL;
                if (!target && current_task && current_task->page_dir != 0) target = current_task;
                if (target && target->page_dir != 0) { // user task
                    target->pending_signals |= (1u << 2); // SIGINT: bit N = signal N
                }
            } else if (character != 0) {
                int next = (key_write_pos + 1) % KEY_BUFFER_SIZE;
                if (next != key_read_pos) {
                    key_buffer[key_write_pos] = character;
                    key_write_pos = next;
                    pushed = 1;
                }
            }
        }
    }
    
    // Wake tasks sleeping on the keyboard buffer.
    if (pushed) {
        wakeup_tasks_waiting_for_io(&key_buffer);
    }
    
    // Send End of Interrupt to PIC
    outb(0x20, 0x20);
}


char keyboard_getchar(void) {
    while (!keyboard_has_char()) {
        // Block instead of busy-polling: the IRQ handler wakes us up.
        fg_reader = current_task;
        sleep_on_io(&key_buffer);
        if (fg_reader == current_task) {
            fg_reader = NULL;
        }
    }
    
    char c = key_buffer[key_read_pos];
    key_read_pos = (key_read_pos + 1) % KEY_BUFFER_SIZE;
    return c;
}


int keyboard_has_char(void) {
    return key_read_pos != key_write_pos;
}


char keyboard_getchar_nb(void) {
    if (key_read_pos == key_write_pos) {
        return 0;
    }
    
    char c = key_buffer[key_read_pos];
    key_read_pos = (key_read_pos + 1) % KEY_BUFFER_SIZE;
    return c;
}

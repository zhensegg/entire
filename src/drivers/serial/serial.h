#ifndef SERIAL_H
#define SERIAL_H

void serial_init(void);
int serial_try_putc(char c);
void serial_putc(char c);
void serial_write(const char* str);

#endif

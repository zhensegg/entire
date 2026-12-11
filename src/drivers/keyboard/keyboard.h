#ifndef KEYBOARD_H
#define KEYBOARD_H

void keyboard_init(void);
int keyboard_getchar(void);
void keyboard_discard_input(void);
int keyboard_has_char(void);
char keyboard_getchar_nb(void);

#endif

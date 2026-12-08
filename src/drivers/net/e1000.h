#ifndef E1000_H
#define E1000_H

#define E1000_RX_DESC_COUNT 32
#define E1000_TX_DESC_COUNT 32
#define E1000_RING_BUFSIZE 2048

int e1000_init(void);
// Process received packets (call from IRQ or the idle loop). Returns count.
void e1000_poll(void);
int e1000_send(const unsigned char* data, unsigned int len);
void e1000_get_mac(unsigned char mac[6]);
int e1000_active(void);

#endif
#ifndef ENTIRE_DNS_WIRE_H
#define ENTIRE_DNS_WIRE_H
#include "entire/dns.h"

#define DNS_PACKET 8192
#define DNS_QUERY 272
#define DNS_HOPS 8

int dns_query(unsigned char* packet, const char* name, unsigned type, unsigned id);
int dns_reply(const unsigned char* packet, unsigned length, const unsigned char* query,
              unsigned query_len, struct dns_answer* out);
#endif

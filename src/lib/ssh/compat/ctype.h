#pragma once
static inline int isdigit(int x) { return x >= '0' && x <= '9'; }
static inline int isupper(int x) { return x >= 'A' && x <= 'Z'; }
static inline int islower(int x) { return x >= 'a' && x <= 'z'; }
static inline int isalpha(int x) { return isupper(x) || islower(x); }
static inline int isalnum(int x) { return isalpha(x) || isdigit(x); }
static inline int tolower(int x) { return isupper(x) ? x + 32 : x; }
static inline int toupper(int x) { return islower(x) ? x - 32 : x; }
static inline int isspace(int x) { return x == ' ' || (x >= 9 && x <= 13); }
static inline int isxdigit(int x) { return isdigit(x) || (tolower(x) >= 'a' && tolower(x) <= 'f'); }
static inline int isprint(int x) { return x >= 32 && x <= 126; }

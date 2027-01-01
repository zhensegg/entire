#ifndef ENTIRE_WOLF_SETTINGS_H
#define ENTIRE_WOLF_SETTINGS_H
#define WOLFCRYPT_ONLY
#define WOLFSSL_WOLFSSH
#define SINGLE_THREADED
#define SIZEOF_SHORT __SIZEOF_SHORT__
#define SIZEOF_INT __SIZEOF_INT__
#define SIZEOF_LONG __SIZEOF_LONG__
#define SIZEOF_LONG_LONG __SIZEOF_LONG_LONG__
#define WOLFSSL_SP_MATH_ALL
#define WOLFSSL_SHA512
#define WC_AES_BITSLICED
#define HAVE_AES_ECB
#define NO_FILESYSTEM
#define NO_ASN_TIME
#define XMALLOC_USER
#define NO_WRITEV
#define WOLFSSL_NO_SOCK
#define NO_DEV_RANDOM
#define NO_DSA
#define NO_RSA
#define NO_DH
#define NO_MD4
#define NO_MD5
#define NO_SHA
#define NO_DES3
#define NO_RC4
#define NO_PWDBASED
#define WOLFSSL_NO_ASM
#define HAVE_HASHDRBG
#define HAVE_ECC
#define ECC_USER_CURVES
#define ECC_TIMING_RESISTANT
#define TFM_TIMING_RESISTANT
#define HAVE_AESGCM
#define GCM_SMALL
#define HAVE_HKDF
#define WOLFSSL_SMALL_STACK
#define WOLFSSH_USER_IO
#define NO_WOLFSSH_CLIENT
#define WOLFSSH_NO_AES_CBC
#define WOLFSSH_NO_AES_CTR
#define WOLFSSH_NO_HMAC_SHA1
#define WOLFSSH_NO_HMAC_SHA1_96
#define DEFAULT_WINDOW_SZ 8192
#define DEFAULT_MAX_PACKET_SZ 8192
#define CUSTOM_RAND_GENERATE_SEED entire_ssh_seed
int entire_ssh_seed(unsigned char* data, unsigned int size);
#endif

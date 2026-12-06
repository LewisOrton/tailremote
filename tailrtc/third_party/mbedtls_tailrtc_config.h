/*
 * Minimal Mbed TLS 3.6.x configuration for TailRTC.
 *
 * Enables only what TailRTC (DTLS 1.2 client/server + DTLS-SRTP + self-signed
 * P-256 X.509 cert + STUN/SCTP HMAC + CSPRNG + RFC 3711 SRTP AES-CTR /
 * HMAC-SHA1) requires, preserving full DTLS 1.2 cipher/curve interoperability
 * with Chrome, Safari, Firefox, and libwebrtc.
 */

#ifndef MBEDTLS_TAILRTC_CONFIG_H
#define MBEDTLS_TAILRTC_CONFIG_H

/* System & platform support */
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_TIMING_C

/* Hardware acceleration where available */
#define MBEDTLS_AESCE_C
#define MBEDTLS_AESNI_C
#define MBEDTLS_AES_FEWER_TABLES
#define MBEDTLS_AES_ROM_TABLES

/* Apple silicon has AES instructions; omit software AES code and tables. */
#if defined(__APPLE__) && defined(__aarch64__)
#define MBEDTLS_AES_USE_HARDWARE_ONLY
#endif

/* Entropy & DRBG */
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C

/* Symmetric crypto: AES (GCM for DTLS 1.2 per RFC 8827, CTR for RFC 3711 SRTP) */
#define MBEDTLS_CIPHER_C
#define MBEDTLS_AES_C
#define MBEDTLS_GCM_C
#define MBEDTLS_CIPHER_MODE_CTR

/* Hashing & HMAC */
#define MBEDTLS_MD_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA256_SMALLER

/* Elliptic-curve cryptography (P-256 + X25519) */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_WINDOW_SIZE 2
#define MBEDTLS_ECP_FIXED_POINT_OPTIM 0
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C

/* ASN.1, PK, and X.509 DER parsing (self-signed cert DER is built in dtls.c) */
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C

/* DTLS 1.2 client/server + DTLS-SRTP (RFC 5764) */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_SRV_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_DTLS
#define MBEDTLS_SSL_DTLS_ANTI_REPLAY
#define MBEDTLS_SSL_DTLS_SRTP
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
#define MBEDTLS_SSL_EXPORT_KEYS
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED

/* Keep binary size minimal: explicitly omit TLS 1.3, RSA, PEM/Base64,
 * legacy/unused ciphers & hashes, debug/error string tables, and FS I/O. */

#endif /* MBEDTLS_TAILRTC_CONFIG_H */

/* P-256 (secp256r1) ECDH для TLS-клиента браузера. */
#ifndef TLS_P256_H
#define TLS_P256_H

#include <stddef.h>
#include <stdint.h>

/* Публичный ключ из приватного скаляра (big-endian 32 байта):
 * out[65] = 0x04 || X || Y. Возвращает 0 при успехе. */
int p256_public(uint8_t out[65], const uint8_t priv[32]);

/* Общий секрет ECDH (X-координата, big-endian 32 байта).
 * peer[65] — несжатый публичный ключ 0x04 || X || Y.
 * Возвращает 0 при успехе, -1 при ошибке/невалидной точке. */
int p256_shared(uint8_t out[32], const uint8_t priv[32], const uint8_t peer[65]);

#endif /* TLS_P256_H */

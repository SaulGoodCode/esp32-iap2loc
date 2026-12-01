// MFi 3.0 authentication: a P-256 ECDSA challenge responder.
//
// The accessory holds a P-256 private key (PKCS#8 DER, identity.pk8) and its certificate chain
// (opaque bytes, certificate.p7b). iOS sends a 32-byte challenge; the accessory answers with a
// 64-byte r||s signature over it, normalized to low-S so it looks like a coprocessor signature.
// Ported from iap2loc Protocol/MfiSigner.cs.
//
// This project ships no authentication material. You supply your own, legally obtained
// identity.pk8 and certificate.p7b (see README). The key never leaves the device.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct iap2_mfi iap2_mfi_t;

/**
 * Parses the PKCS#8 DER private key and checks it is P-256. Returns NULL on any failure (bad
 * format, wrong curve, out of memory). mbedTLS-backed, so available on the target and on host
 * builds compiled with IAP2_HAVE_MBEDTLS.
 */
iap2_mfi_t *iap2_mfi_create(const uint8_t *pkcs8_der, size_t len);
void iap2_mfi_destroy(iap2_mfi_t *m);

/**
 * Signs the 32-byte challenge as a digest and writes a 64-byte r||s (big-endian, low-S) to out.
 * Returns 0 on success, non-zero on failure. challenge_len must be 32 (MFi 3.0); MFi 2.0C
 * (RSA/SHA-1) is not supported.
 */
int iap2_mfi_sign(iap2_mfi_t *m, const uint8_t *challenge, size_t challenge_len, uint8_t out[64]);

/**
 * Pure helper, always available (host tests included): writes r||s into out, replacing s with
 * (n - s) when s exceeds half the P-256 group order, so the signature is low-S. r and s are
 * 32-byte big-endian. Separated out because it carries the only tricky arithmetic.
 */
void iap2_mfi_pack_low_s(const uint8_t r[32], const uint8_t s[32], uint8_t out[64]);

#ifdef __cplusplus
}
#endif

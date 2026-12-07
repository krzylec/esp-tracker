// Per-device TLS identity for the HTTPS panel: a self-signed ECDSA P-256 certificate created on first boot and kept in NVS.
// No key is embedded in the firmware; the private key never leaves the device (not in backups, API, logs or diag).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

// Loads the identity from NVS or generates and stores a new one. Blocks for up to about a second on first boot, so call it
// from a non-LVGL task. The returned PEM buffers are NUL-terminated (the lengths include the NUL), live in PSRAM and stay
// valid for the whole run. On error nothing is returned and HTTPS must stay off.
esp_err_t tls_identity_load_or_create(const uint8_t **cert_pem, size_t *cert_len, const uint8_t **key_pem, size_t *key_len);

// Adds the "tls" object for /api/diag: source, gen_ms, cert_len, error, fingerprint_sha256_prefix (never key material).
void tls_identity_diag(cJSON *o);

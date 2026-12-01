// IdentificationInformation (0x1D01) for a plain MFi GPS accessory.
// Ported from iap2loc Protocol/Identification.cs + AccessoryProfile.cs (same bytes as catgo's
// Wire.identification()).
//
// What iOS cares about:
//   param 6   messages the accessory sends     → must include 0xFFFB LocationInformation
//   param 7   messages the accessory receives  → must include 0xFFFA / 0xFFFC
//   group 17  Bluetooth transport component    → mandatory; carries the accessory's own BT MAC
//   group 22  location component               → without it iOS never subscribes to location
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "iap2_csm.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[48];
    char model[32];
    char manufacturer[32];
    char serial[32];
    char firmware[16];
    char hardware[16];
} iap2_identity_t;

/**
 * Fills the iap2loc defaults and rotates the serial like AccessoryProfile.Rotate():
 * serial = "LC" + 12 hex digits from `random6`, name = `name_prefix` + " " + last 4 of serial.
 * Pass NULL for `random6` to keep the fixed default serial "LOC000000001".
 */
void iap2_identity_init(iap2_identity_t *id, const char *name_prefix, const char *model,
                        const char *manufacturer, const uint8_t random6[6]);

/** Builds the 0x1D01 parameter block into `out` (reset first). Returns false on OOM. */
bool iap2_identification_build(iap2_buf_t *out, const iap2_identity_t *id, const uint8_t bt_mac[6]);

/** Human hint for a parameter id listed in IdentificationRejected (0x1D03), or NULL. */
const char *iap2_identification_reject_hint(uint16_t param_id);

#ifdef __cplusplus
}
#endif

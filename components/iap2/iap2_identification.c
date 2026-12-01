#include "iap2_identification.h"

#include <stdio.h>
#include <string.h>

static const uint16_t CORE_SENT[] = {
    0xAA01, // AuthenticationCertificate
    0xAA03, // AuthenticationResponse
    0xFFFB, // LocationInformation
};

static const uint16_t CORE_RECEIVED[] = {
    0xAA00, // RequestAuthenticationCertificate
    0xAA02, // RequestAuthenticationChallengeResponse
    0xAA04, // AuthenticationFailed
    0xAA05, // AuthenticationSucceeded
    0xFFFA, // StartLocationInformation
    0xFFFC, // StopLocationInformation
};

static void copy(char *dst, size_t cap, const char *src, const char *fallback)
{
    if (src == NULL || src[0] == 0) {
        src = fallback;
    }
    snprintf(dst, cap, "%s", src);
}

void iap2_identity_init(iap2_identity_t *id, const char *name_prefix, const char *model,
                        const char *manufacturer, const uint8_t random6[6])
{
    memset(id, 0, sizeof(*id));
    copy(id->model, sizeof(id->model), model, "Loc1,1");
    copy(id->manufacturer, sizeof(id->manufacturer), manufacturer, "carplay-loc");
    copy(id->firmware, sizeof(id->firmware), "0.1.0", NULL);
    copy(id->hardware, sizeof(id->hardware), "1.0", NULL);

    const char *prefix = (name_prefix && name_prefix[0]) ? name_prefix : "iAP2 Loc";
    if (random6 == NULL) {
        copy(id->serial, sizeof(id->serial), "LOC000000001", NULL);
        copy(id->name, sizeof(id->name), prefix, NULL);
        return;
    }
    snprintf(id->serial, sizeof(id->serial), "LC%02X%02X%02X%02X%02X%02X", random6[0], random6[1],
             random6[2], random6[3], random6[4], random6[5]);
    size_t len = strlen(id->serial);
    snprintf(id->name, sizeof(id->name), "%s %s", prefix, id->serial + len - 4);
}

bool iap2_identification_build(iap2_buf_t *out, const iap2_identity_t *id, const uint8_t bt_mac[6])
{
    out->len = 0;
    out->oom = false;

    iap2_param_str(out, 0, id->name);
    iap2_param_str(out, 1, id->model);
    iap2_param_str(out, 2, id->manufacturer);
    iap2_param_str(out, 3, id->serial);
    iap2_param_str(out, 4, id->firmware);
    iap2_param_str(out, 5, id->hardware);
    iap2_param_u16_list(out, 6, CORE_SENT, sizeof(CORE_SENT) / sizeof(CORE_SENT[0]));
    iap2_param_u16_list(out, 7, CORE_RECEIVED, sizeof(CORE_RECEIVED) / sizeof(CORE_RECEIVED[0]));
    iap2_param_u8(out, 8, 0);   // no USB power source
    iap2_param_u16(out, 9, 20); // carried over from the working implementations, undocumented
    iap2_param_str(out, 12, "en");
    iap2_param_str(out, 13, "en");

    // Bluetooth transport component. Mandatory: without it iOS rejects with 0x1D03 (offending 17).
    size_t transport = iap2_group_begin(out, 17);
    iap2_param_u16(out, 0, 0);       // component id
    iap2_param_str(out, 1, "blue");  // component name
    iap2_param_void(out, 2);
    iap2_param(out, 3, bt_mac, 6);   // the accessory's Bluetooth address, raw 6 bytes
    iap2_param_str(out, 4, "blue");  // transport type
    iap2_param_void(out, 5);
    iap2_group_end(out, transport);

    // Location component.
    size_t location = iap2_group_begin(out, 22);
    iap2_param_u16(out, 0, 0);
    iap2_param_str(out, 1, id->name);
    iap2_param_void(out, 17);
    iap2_param_void(out, 18);
    iap2_group_end(out, location);

    return !out->oom;
}

const char *iap2_identification_reject_hint(uint16_t param_id)
{
    switch (param_id) {
    case 6:
        return "declared messages sent: iOS refuses one of them";
    case 7:
        return "declared messages received: iOS refuses one of them";
    case 16:
        return "USB transport component";
    case 17:
        return "Bluetooth transport component missing or malformed (check the MAC in param 3)";
    case 22:
        return "location component: check the nested parameters";
    case 24:
        return "Wi-Fi transport component";
    default:
        return NULL;
    }
}

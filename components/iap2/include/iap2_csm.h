// iAP2 control-session messages (CSM).
//
//   message:   40 40 | length(2) | message id(2) | parameters...
//   parameter: length(2) | id(2) | data          (length includes the 4 header bytes)
//
// All multi-byte fields are big-endian. Ported from iap2loc Protocol/Csm.cs.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Growable byte buffer used to build parameter blocks. `oom` sticks once an allocation fails. */
typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool oom;
} iap2_buf_t;

void iap2_buf_init(iap2_buf_t *b);
void iap2_buf_free(iap2_buf_t *b);
void iap2_buf_append(iap2_buf_t *b, const void *data, size_t len);

void iap2_param(iap2_buf_t *b, uint16_t id, const void *data, size_t len);
void iap2_param_u8(iap2_buf_t *b, uint16_t id, uint8_t value);
void iap2_param_u16(iap2_buf_t *b, uint16_t id, uint16_t value);
/** iAP2 strings are NUL terminated (the terminator is part of the payload). */
void iap2_param_str(iap2_buf_t *b, uint16_t id, const char *value);
void iap2_param_void(iap2_buf_t *b, uint16_t id);
void iap2_param_u16_list(iap2_buf_t *b, uint16_t id, const uint16_t *values, size_t count);

/** Nested group: begin returns a mark that must be passed to end, which patches the length. */
size_t iap2_group_begin(iap2_buf_t *b, uint16_t id);
void iap2_group_end(iap2_buf_t *b, size_t mark);

/** Writes a full CSM (header + params) into `out` (which is reset first). */
bool iap2_csm_encode(iap2_buf_t *out, uint16_t message_id, const uint8_t *params, size_t params_len);

/** Iterates a parameter block. Returns false at the end or on malformed data (check `error`). */
typedef struct {
    const uint8_t *p;
    size_t remaining;
    bool error;
} iap2_param_iter_t;

void iap2_param_iter_init(iap2_param_iter_t *it, const uint8_t *params, size_t len);
bool iap2_param_next(iap2_param_iter_t *it, uint16_t *id, const uint8_t **data, size_t *len);

/** True when the whole block parses. */
bool iap2_params_valid(const uint8_t *params, size_t len);

/** Finds parameter `id`; later duplicates win, which is what iOS does. */
bool iap2_param_find(const uint8_t *params, size_t len, uint16_t id, const uint8_t **data, size_t *data_len);

#ifdef __cplusplus
}
#endif

#include "iap2_csm.h"

#include <stdlib.h>
#include <string.h>

void iap2_buf_init(iap2_buf_t *b)
{
    memset(b, 0, sizeof(*b));
}

void iap2_buf_free(iap2_buf_t *b)
{
    free(b->data);
    memset(b, 0, sizeof(*b));
}

static bool reserve(iap2_buf_t *b, size_t extra)
{
    if (b->oom) {
        return false;
    }
    if (b->len + extra <= b->cap) {
        return true;
    }
    size_t cap = b->cap ? b->cap * 2 : 64;
    while (cap < b->len + extra) {
        cap *= 2;
    }
    uint8_t *next = realloc(b->data, cap);
    if (next == NULL) {
        b->oom = true;
        return false;
    }
    b->data = next;
    b->cap = cap;
    return true;
}

void iap2_buf_append(iap2_buf_t *b, const void *data, size_t len)
{
    if (len == 0 || !reserve(b, len)) {
        return;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
}

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

void iap2_param(iap2_buf_t *b, uint16_t id, const void *data, size_t len)
{
    if (len + 4 > 0xFFFF) {
        b->oom = true;
        return;
    }
    uint8_t header[4];
    put_u16(header, (uint16_t)(len + 4));
    put_u16(header + 2, id);
    iap2_buf_append(b, header, sizeof(header));
    iap2_buf_append(b, data, len);
}

void iap2_param_u8(iap2_buf_t *b, uint16_t id, uint8_t value)
{
    iap2_param(b, id, &value, 1);
}

void iap2_param_u16(iap2_buf_t *b, uint16_t id, uint16_t value)
{
    uint8_t v[2];
    put_u16(v, value);
    iap2_param(b, id, v, 2);
}

void iap2_param_str(iap2_buf_t *b, uint16_t id, const char *value)
{
    iap2_param(b, id, value, strlen(value) + 1);
}

void iap2_param_void(iap2_buf_t *b, uint16_t id)
{
    iap2_param(b, id, NULL, 0);
}

void iap2_param_u16_list(iap2_buf_t *b, uint16_t id, const uint16_t *values, size_t count)
{
    size_t mark = iap2_group_begin(b, id);
    for (size_t i = 0; i < count; i++) {
        uint8_t v[2];
        put_u16(v, values[i]);
        iap2_buf_append(b, v, 2);
    }
    iap2_group_end(b, mark);
}

size_t iap2_group_begin(iap2_buf_t *b, uint16_t id)
{
    size_t mark = b->len;
    uint8_t header[4] = {0, 0, (uint8_t)(id >> 8), (uint8_t)id};
    iap2_buf_append(b, header, sizeof(header));
    return mark;
}

void iap2_group_end(iap2_buf_t *b, size_t mark)
{
    if (b->oom || mark + 4 > b->len) {
        return;
    }
    size_t length = b->len - mark;
    if (length > 0xFFFF) {
        b->oom = true;
        return;
    }
    put_u16(b->data + mark, (uint16_t)length);
}

bool iap2_csm_encode(iap2_buf_t *out, uint16_t message_id, const uint8_t *params, size_t params_len)
{
    out->len = 0;
    size_t length = 6 + params_len;
    if (length > 0xFFFF) {
        return false;
    }
    uint8_t header[6] = {0x40, 0x40};
    put_u16(header + 2, (uint16_t)length);
    put_u16(header + 4, message_id);
    iap2_buf_append(out, header, sizeof(header));
    iap2_buf_append(out, params, params_len);
    return !out->oom;
}

void iap2_param_iter_init(iap2_param_iter_t *it, const uint8_t *params, size_t len)
{
    it->p = params;
    it->remaining = len;
    it->error = false;
}

bool iap2_param_next(iap2_param_iter_t *it, uint16_t *id, const uint8_t **data, size_t *len)
{
    if (it->error || it->remaining < 4) {
        // Trailing bytes shorter than a header are ignored, matching the C# parser.
        return false;
    }
    size_t length = ((size_t)it->p[0] << 8) | it->p[1];
    if (length < 4 || length > it->remaining) {
        it->error = true;
        return false;
    }
    *id = (uint16_t)((it->p[2] << 8) | it->p[3]);
    *data = it->p + 4;
    *len = length - 4;
    it->p += length;
    it->remaining -= length;
    return true;
}

bool iap2_params_valid(const uint8_t *params, size_t len)
{
    iap2_param_iter_t it;
    uint16_t id;
    const uint8_t *data;
    size_t data_len;
    iap2_param_iter_init(&it, params, len);
    while (iap2_param_next(&it, &id, &data, &data_len)) {
    }
    return !it.error;
}

bool iap2_param_find(const uint8_t *params, size_t len, uint16_t id, const uint8_t **data, size_t *data_len)
{
    iap2_param_iter_t it;
    uint16_t cur;
    const uint8_t *d;
    size_t l;
    bool found = false;
    iap2_param_iter_init(&it, params, len);
    while (iap2_param_next(&it, &cur, &d, &l)) {
        if (cur == id) {
            *data = d;
            *data_len = l;
            found = true;
        }
    }
    return found;
}

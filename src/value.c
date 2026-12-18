#include "internal.h"

#include <math.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sio_error_clear(sio_error_t *err) {
    if (!err) {
        return;
    }
    err->code = SIO_OK;
    err->message[0] = '\0';
}

void sio_error_set(sio_error_t *err, sio_status_t code, const char *fmt, ...) {
    if (!err) {
        return;
    }
    err->code = code;
    if (!fmt) {
        err->message[0] = '\0';
        return;
    }
    va_list args;
    va_start(args, fmt);
    vsnprintf(err->message, sizeof(err->message), fmt, args);
    va_end(args);
}

void sio_free_string(char *s) {
    free(s);
}

void sio_free_string_array(char **arr, size_t count) {
    if (!arr) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        free(arr[i]);
    }
    free(arr);
}

char *sio_strdup(const char *s) {
    if (!s) {
        return NULL;
    }
    const size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, s, len + 1);
    return copy;
}

char *sio_strndup(const char *s, size_t n) {
    if (!s) {
        return NULL;
    }
    char *copy = (char *)malloc(n + 1);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, s, n);
    copy[n] = '\0';
    return copy;
}

/* Sorted unique string set */
void sio_str_set_init(sio_str_set_t *set) {
    set->items = NULL;
    set->count = 0;
    set->capacity = 0;
}

void sio_str_set_free(sio_str_set_t *set) {
    if (!set) {
        return;
    }
    for (size_t i = 0; i < set->count; ++i) {
        free(set->items[i]);
    }
    free(set->items);
    set->items = NULL;
    set->count = 0;
    set->capacity = 0;
}

static size_t str_set_lower_bound(const sio_str_set_t *set, const char *s, bool *found) {
    size_t lo = 0;
    size_t hi = set->count;
    *found = false;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const int cmp = strcmp(set->items[mid], s);
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            if (cmp == 0) {
                *found = true;
            }
            hi = mid;
        }
    }
    return lo;
}

sio_status_t sio_str_set_clone(sio_str_set_t *dst, const sio_str_set_t *src) {
    sio_str_set_init(dst);
    if (!src || src->count == 0) {
        return SIO_OK;
    }
    dst->items = (char **)calloc(src->count, sizeof(char *));
    if (!dst->items) {
        return SIO_ERR_OOM;
    }
    dst->capacity = src->count;
    for (size_t i = 0; i < src->count; ++i) {
        dst->items[i] = sio_strdup(src->items[i]);
        if (!dst->items[i]) {
            sio_str_set_free(dst);
            return SIO_ERR_OOM;
        }
        dst->count++;
    }
    return SIO_OK;
}

sio_status_t sio_str_set_add(sio_str_set_t *set, const char *s) {
    if (!set || !s) {
        return SIO_ERR_INVALID_ARG;
    }
    bool found = false;
    const size_t pos = str_set_lower_bound(set, s, &found);
    if (found) {
        return SIO_OK;
    }
    if (set->count == set->capacity) {
        const size_t new_cap = set->capacity == 0 ? 8 : set->capacity * 2;
        char **new_items = (char **)realloc(set->items, new_cap * sizeof(char *));
        if (!new_items) {
            return SIO_ERR_OOM;
        }
        set->items = new_items;
        set->capacity = new_cap;
    }
    char *copy = sio_strdup(s);
    if (!copy) {
        return SIO_ERR_OOM;
    }
    if (pos < set->count) {
        memmove(&set->items[pos + 1], &set->items[pos], (set->count - pos) * sizeof(char *));
    }
    set->items[pos] = copy;
    set->count++;
    return SIO_OK;
}

bool sio_str_set_remove(sio_str_set_t *set, const char *s) {
    if (!set || !s) {
        return false;
    }
    bool found = false;
    const size_t pos = str_set_lower_bound(set, s, &found);
    if (!found) {
        return false;
    }
    free(set->items[pos]);
    if (pos + 1 < set->count) {
        memmove(&set->items[pos], &set->items[pos + 1], (set->count - pos - 1) * sizeof(char *));
    }
    set->count--;
    return true;
}

bool sio_str_set_contains(const sio_str_set_t *set, const char *s) {
    if (!set || !s || set->count == 0) {
        return false;
    }
    bool found = false;
    (void)str_set_lower_bound(set, s, &found);
    return found;
}

/* Order-preserving string list */
void sio_str_list_init(sio_str_list_t *list) {
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

void sio_str_list_free(sio_str_list_t *list) {
    if (!list) {
        return;
    }
    for (size_t i = 0; i < list->count; ++i) {
        free(list->items[i]);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

sio_status_t sio_str_list_clone(sio_str_list_t *dst, const sio_str_list_t *src) {
    sio_str_list_init(dst);
    if (!src || src->count == 0) {
        return SIO_OK;
    }
    dst->items = (char **)calloc(src->count, sizeof(char *));
    if (!dst->items) {
        return SIO_ERR_OOM;
    }
    dst->capacity = src->count;
    for (size_t i = 0; i < src->count; ++i) {
        dst->items[i] = sio_strdup(src->items[i]);
        if (!dst->items[i]) {
            sio_str_list_free(dst);
            return SIO_ERR_OOM;
        }
        dst->count++;
    }
    return SIO_OK;
}

sio_status_t sio_str_list_push(sio_str_list_t *list, const char *s) {
    if (!list || !s) {
        return SIO_ERR_INVALID_ARG;
    }
    if (list->count == list->capacity) {
        const size_t new_cap = list->capacity == 0 ? 8 : list->capacity * 2;
        char **new_items = (char **)realloc(list->items, new_cap * sizeof(char *));
        if (!new_items) {
            return SIO_ERR_OOM;
        }
        list->items = new_items;
        list->capacity = new_cap;
    }
    char *copy = sio_strdup(s);
    if (!copy) {
        return SIO_ERR_OOM;
    }
    list->items[list->count++] = copy;
    return SIO_OK;
}

bool sio_str_list_contains(const sio_str_list_t *list, const char *s) {
    if (!list || !s) {
        return false;
    }
    for (size_t i = 0; i < list->count; ++i) {
        if (strcmp(list->items[i], s) == 0) {
            return true;
        }
    }
    return false;
}

/* Values */
sio_value_t sio_value_null(void) {
    sio_value_t v;
    v.kind = SIO_VAL_NULL;
    v.as.int_val = 0;
    return v;
}

sio_value_t sio_value_bool(bool b) {
    sio_value_t v;
    v.kind = SIO_VAL_BOOL;
    v.as.bool_val = b;
    return v;
}

sio_value_t sio_value_int(int64_t i) {
    sio_value_t v;
    v.kind = SIO_VAL_INT;
    v.as.int_val = i;
    return v;
}

sio_value_t sio_value_double(double d) {
    sio_value_t v;
    v.kind = SIO_VAL_DOUBLE;
    v.as.double_val = d;
    return v;
}

sio_value_t sio_value_string(const char *s) {
    sio_value_t v;
    v.kind = SIO_VAL_STRING;
    v.as.str_val = sio_strdup(s ? s : "");
    return v;
}

sio_status_t sio_value_copy(sio_value_t *dst, const sio_value_t *src) {
    if (!dst || !src) {
        return SIO_ERR_INVALID_ARG;
    }
    if (src->kind == SIO_VAL_STRING) {
        char *copy = sio_strdup(src->as.str_val ? src->as.str_val : "");
        if (!copy) {
            return SIO_ERR_OOM;
        }
        dst->kind = SIO_VAL_STRING;
        dst->as.str_val = copy;
        return SIO_OK;
    }
    *dst = *src;
    return SIO_OK;
}

void sio_value_free(sio_value_t *v) {
    if (!v) {
        return;
    }
    if (v->kind == SIO_VAL_STRING) {
        free(v->as.str_val);
        v->as.str_val = NULL;
    }
    v->kind = SIO_VAL_NULL;
}

bool sio_value_equals(const sio_value_t *a, const sio_value_t *b) {
    if (!a || !b) {
        return a == b;
    }
    if (a->kind != b->kind) {
        return false;
    }
    switch (a->kind) {
        case SIO_VAL_NULL:
            return true;
        case SIO_VAL_BOOL:
            return a->as.bool_val == b->as.bool_val;
        case SIO_VAL_INT:
            return a->as.int_val == b->as.int_val;
        case SIO_VAL_DOUBLE: {
            /* Compare normalized bit patterns: -0.0 == +0.0, and identical
               NaN payloads compare equal. This matches the digest contract. */
            double da = (a->as.double_val == 0.0) ? 0.0 : a->as.double_val;
            double db = (b->as.double_val == 0.0) ? 0.0 : b->as.double_val;
            uint64_t ba = 0, bb = 0;
            memcpy(&ba, &da, sizeof(ba));
            memcpy(&bb, &db, sizeof(bb));
            return ba == bb;
        }
        case SIO_VAL_STRING: {
            const char *sa = a->as.str_val ? a->as.str_val : "";
            const char *sb = b->as.str_val ? b->as.str_val : "";
            return strcmp(sa, sb) == 0;
        }
    }
    return false;
}

bool sio_value_as_bool(const sio_value_t *v, bool fallback) {
    if (v && v->kind == SIO_VAL_BOOL) {
        return v->as.bool_val;
    }
    return fallback;
}

int64_t sio_value_as_int(const sio_value_t *v, int64_t fallback) {
    if (v && v->kind == SIO_VAL_INT) {
        return v->as.int_val;
    }
    return fallback;
}

double sio_value_as_double(const sio_value_t *v, double fallback) {
    if (!v) {
        return fallback;
    }
    if (v->kind == SIO_VAL_DOUBLE) {
        return v->as.double_val;
    }
    if (v->kind == SIO_VAL_INT) {
        return (double)v->as.int_val;
    }
    return fallback;
}

const char *sio_value_as_string(const sio_value_t *v, const char *fallback) {
    if (v && v->kind == SIO_VAL_STRING && v->as.str_val) {
        return v->as.str_val;
    }
    return fallback;
}

void sio_value_format(const sio_value_t *v, char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return;
    }
    if (!v) {
        snprintf(buf, cap, "null");
        return;
    }
    switch (v->kind) {
        case SIO_VAL_NULL:
            snprintf(buf, cap, "null");
            break;
        case SIO_VAL_BOOL:
            snprintf(buf, cap, "%s", v->as.bool_val ? "true" : "false");
            break;
        case SIO_VAL_INT:
            snprintf(buf, cap, "%lld", (long long)v->as.int_val);
            break;
        case SIO_VAL_DOUBLE:
            snprintf(buf, cap, "%g", v->as.double_val);
            break;
        case SIO_VAL_STRING:
            snprintf(buf, cap, "%s", v->as.str_val ? v->as.str_val : "");
            break;
    }
}

/* Sorted KV map */
void sio_kv_map_init(sio_kv_map_t *map) {
    map->items = NULL;
    map->count = 0;
    map->capacity = 0;
}

void sio_kv_map_free(sio_kv_map_t *map) {
    if (!map) {
        return;
    }
    for (size_t i = 0; i < map->count; ++i) {
        free(map->items[i].key);
        sio_value_free(&map->items[i].value);
    }
    free(map->items);
    map->items = NULL;
    map->count = 0;
    map->capacity = 0;
}

static size_t kv_map_lower_bound(const sio_kv_map_t *map, const char *key, bool *found) {
    size_t lo = 0;
    size_t hi = map->count;
    *found = false;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const int cmp = strcmp(map->items[mid].key, key);
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            if (cmp == 0) {
                *found = true;
            }
            hi = mid;
        }
    }
    return lo;
}

sio_status_t sio_kv_map_clone(sio_kv_map_t *dst, const sio_kv_map_t *src) {
    sio_kv_map_init(dst);
    if (!src || src->count == 0) {
        return SIO_OK;
    }
    dst->items = (sio_kv_entry_t *)calloc(src->count, sizeof(sio_kv_entry_t));
    if (!dst->items) {
        return SIO_ERR_OOM;
    }
    dst->capacity = src->count;
    for (size_t i = 0; i < src->count; ++i) {
        dst->items[i].key = sio_strdup(src->items[i].key);
        if (!dst->items[i].key) {
            sio_kv_map_free(dst);
            return SIO_ERR_OOM;
        }
        if (sio_value_copy(&dst->items[i].value, &src->items[i].value) != SIO_OK) {
            free(dst->items[i].key);
            dst->items[i].key = NULL;
            sio_kv_map_free(dst);
            return SIO_ERR_OOM;
        }
        dst->count++;
    }
    return SIO_OK;
}

sio_status_t sio_kv_map_set(sio_kv_map_t *map, const char *key, const sio_value_t *val) {
    if (!map || !key || key[0] == '\0' || !val) {
        return SIO_ERR_INVALID_ARG;
    }
    if (val->kind == SIO_VAL_STRING && !val->as.str_val) {
        return SIO_ERR_OOM;
    }
    /* Copy val before touching map storage: val may alias an entry in this
       same map, and the upcoming realloc/memmove would invalidate it. */
    sio_value_t val_copy;
    const sio_status_t copy_st = sio_value_copy(&val_copy, val);
    if (copy_st != SIO_OK) {
        return copy_st;
    }
    bool found = false;
    const size_t pos = kv_map_lower_bound(map, key, &found);
    if (found) {
        sio_value_free(&map->items[pos].value);
        map->items[pos].value = val_copy;
        return SIO_OK;
    }

    if (map->count == map->capacity) {
        const size_t new_cap = map->capacity == 0 ? 8 : map->capacity * 2;
        sio_kv_entry_t *new_items = (sio_kv_entry_t *)realloc(map->items, new_cap * sizeof(sio_kv_entry_t));
        if (!new_items) {
            sio_value_free(&val_copy);
            return SIO_ERR_OOM;
        }
        map->items = new_items;
        map->capacity = new_cap;
    }

    char *key_copy = sio_strdup(key);
    if (!key_copy) {
        sio_value_free(&val_copy);
        return SIO_ERR_OOM;
    }

    if (pos < map->count) {
        memmove(&map->items[pos + 1], &map->items[pos], (map->count - pos) * sizeof(sio_kv_entry_t));
    }
    map->items[pos].key = key_copy;
    map->items[pos].value = val_copy;
    map->count++;
    return SIO_OK;
}

sio_status_t sio_kv_map_set_bool(sio_kv_map_t *map, const char *key, bool val) {
    sio_value_t v = sio_value_bool(val);
    return sio_kv_map_set(map, key, &v);
}

sio_status_t sio_kv_map_set_int(sio_kv_map_t *map, const char *key, int64_t val) {
    sio_value_t v = sio_value_int(val);
    return sio_kv_map_set(map, key, &v);
}

sio_status_t sio_kv_map_set_double(sio_kv_map_t *map, const char *key, double val) {
    sio_value_t v = sio_value_double(val);
    return sio_kv_map_set(map, key, &v);
}

sio_status_t sio_kv_map_set_string(sio_kv_map_t *map, const char *key, const char *val) {
    sio_value_t v = sio_value_string(val);
    const sio_status_t st = sio_kv_map_set(map, key, &v);
    sio_value_free(&v);
    return st;
}

bool sio_kv_map_erase(sio_kv_map_t *map, const char *key) {
    if (!map || !key) {
        return false;
    }
    bool found = false;
    const size_t pos = kv_map_lower_bound(map, key, &found);
    if (!found) {
        return false;
    }
    free(map->items[pos].key);
    sio_value_free(&map->items[pos].value);
    if (pos + 1 < map->count) {
        memmove(&map->items[pos], &map->items[pos + 1], (map->count - pos - 1) * sizeof(sio_kv_entry_t));
    }
    map->count--;
    return true;
}

const sio_value_t *sio_kv_map_find(const sio_kv_map_t *map, const char *key) {
    if (!map || !key || map->count == 0) {
        return NULL;
    }
    bool found = false;
    const size_t pos = kv_map_lower_bound(map, key, &found);
    if (!found) {
        return NULL;
    }
    return &map->items[pos].value;
}

bool sio_kv_map_equals(const sio_kv_map_t *a, const sio_kv_map_t *b) {
    if (!a || !b) {
        return a == b;
    }
    if (a->count != b->count) {
        return false;
    }
    for (size_t i = 0; i < a->count; ++i) {
        if (strcmp(a->items[i].key, b->items[i].key) != 0) {
            return false;
        }
        if (!sio_value_equals(&a->items[i].value, &b->items[i].value)) {
            return false;
        }
    }
    return true;
}

/* JSON helpers */
cJSON *sio_value_to_cjson(const sio_value_t *v) {
    if (!v) {
        return cJSON_CreateNull();
    }
    switch (v->kind) {
        case SIO_VAL_NULL:
            return cJSON_CreateNull();
        case SIO_VAL_BOOL:
            return cJSON_CreateBool(v->as.bool_val);
        case SIO_VAL_INT: {
            char buf[32];
            snprintf(buf, sizeof(buf), "%lld", (long long)v->as.int_val);
            cJSON *obj = cJSON_CreateObject();
            if (!obj ||
                cJSON_AddStringToObject(obj, "$type", "i64") == NULL ||
                cJSON_AddStringToObject(obj, "$value", buf) == NULL) {
                cJSON_Delete(obj);
                return NULL;
            }
            return obj;
        }
        case SIO_VAL_DOUBLE: {
            uint64_t bits = 0;
            memcpy(&bits, &v->as.double_val, sizeof(bits));
            char buf[32];
            snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)bits);
            cJSON *obj = cJSON_CreateObject();
            if (!obj ||
                cJSON_AddStringToObject(obj, "$type", "f64") == NULL ||
                cJSON_AddStringToObject(obj, "$value", buf) == NULL) {
                cJSON_Delete(obj);
                return NULL;
            }
            return obj;
        }
        case SIO_VAL_STRING:
            return cJSON_CreateString(v->as.str_val ? v->as.str_val : "");
    }
    return cJSON_CreateNull();
}

static bool is_decimal_i64(const char *s, int64_t *out) {
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t i = 0;
    if (s[0] == '-') {
        i = 1;
    }
    if (s[i] == '\0') {
        return false;
    }
    for (; s[i] != '\0'; ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    errno = 0;
    char *end = NULL;
    const long long value = strtoll(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0') {
        return false;
    }
    *out = (int64_t)value;
    return true;
}

static bool is_f64_bits(const char *s, double *out) {
    if (!s || strlen(s) != 16) {
        return false;
    }
    for (size_t i = 0; i < 16; ++i) {
        const char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    errno = 0;
    char *end = NULL;
    const unsigned long long value = strtoull(s, &end, 16);
    if (errno == ERANGE || end == s || *end != '\0') {
        return false;
    }
    const uint64_t bits = (uint64_t)value;
    memcpy(out, &bits, sizeof(*out));
    return true;
}

sio_status_t sio_value_from_cjson(const cJSON *j, sio_value_t *out, sio_error_t *err) {
    if (!j || !out) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Null argument in sio_value_from_cjson");
        return SIO_ERR_INVALID_ARG;
    }
    if (cJSON_IsNull(j)) {
        *out = sio_value_null();
        return SIO_OK;
    }
    if (cJSON_IsBool(j)) {
        *out = sio_value_bool(cJSON_IsTrue(j));
        return SIO_OK;
    }
    if (cJSON_IsNumber(j)) {
        const double d = j->valuedouble;
        if (!isfinite(d)) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Non-finite JSON number");
            return SIO_ERR_JSON_PARSE;
        }
        if (floor(d) == d && d >= -9007199254740991.0 && d <= 9007199254740991.0) {
            *out = sio_value_int((int64_t)d);
        } else {
            *out = sio_value_double(d);
        }
        return SIO_OK;
    }
    if (cJSON_IsString(j)) {
        const char *s = cJSON_GetStringValue(j);
        *out = sio_value_string(s ? s : "");
        if (!out->as.str_val) {
            sio_error_set(err, SIO_ERR_OOM, "Out of memory copying JSON string");
            return SIO_ERR_OOM;
        }
        return SIO_OK;
    }
    if (cJSON_IsObject(j)) {
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(j, "$type");
        const cJSON *raw = cJSON_GetObjectItemCaseSensitive(j, "$value");
        if (cJSON_GetArraySize(j) != 2 || !cJSON_IsString(type) || !cJSON_IsString(raw)) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Unsupported JSON object for sio_value_t");
            return SIO_ERR_JSON_PARSE;
        }
        if (strcmp(type->valuestring, "i64") == 0) {
            int64_t value = 0;
            if (!is_decimal_i64(raw->valuestring, &value)) {
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid typed i64 scalar");
                return SIO_ERR_JSON_PARSE;
            }
            *out = sio_value_int(value);
            return SIO_OK;
        }
        if (strcmp(type->valuestring, "f64") == 0) {
            double value = 0.0;
            if (!is_f64_bits(raw->valuestring, &value)) {
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid typed f64 scalar");
                return SIO_ERR_JSON_PARSE;
            }
            *out = sio_value_double(value);
            return SIO_OK;
        }
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Unknown typed scalar '$type'");
        return SIO_ERR_JSON_PARSE;
    }
    sio_error_set(err, SIO_ERR_JSON_PARSE, "Unsupported JSON type for sio_value_t (expected scalar)");
    return SIO_ERR_JSON_PARSE;
}

bool sio_cjson_add_take(cJSON *object, const char *key, cJSON *item) {
    if (!object || !key || !item) {
        cJSON_Delete(item);
        return false;
    }
    if (!cJSON_AddItemToObject(object, key, item)) {
        cJSON_Delete(item);
        return false;
    }
    return true;
}

bool sio_u64_from_decimal(const char *s, uint64_t *out) {
    if (!s || s[0] == '\0' || !out) {
        return false;
    }
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    errno = 0;
    char *end = NULL;
    const unsigned long long value = strtoull(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0') {
        return false;
    }
    *out = (uint64_t)value;
    return true;
}

bool sio_u64_from_cjson(const cJSON *j, uint64_t *out) {
    if (!j || !out) {
        return false;
    }
    if (cJSON_IsString(j)) {
        return sio_u64_from_decimal(j->valuestring, out);
    }
    if (cJSON_IsNumber(j)) {
        const double d = j->valuedouble;
        if (!isfinite(d) || d < 0.0 || floor(d) != d || d > 9007199254740991.0) {
            return false;
        }
        *out = (uint64_t)d;
        return true;
    }
    return false;
}

cJSON *sio_kv_map_to_cjson(const sio_kv_map_t *map) {
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        return NULL;
    }
    if (!map) {
        return obj;
    }
    for (size_t i = 0; i < map->count; ++i) {
        cJSON *val = sio_value_to_cjson(&map->items[i].value);
        if (!sio_cjson_add_take(obj, map->items[i].key, val)) {
            cJSON_Delete(obj);
            return NULL;
        }
    }
    return obj;
}

sio_status_t sio_kv_map_from_cjson(const cJSON *j, sio_kv_map_t *out, sio_error_t *err) {
    if (!j || !cJSON_IsObject(j) || !out) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Expected JSON object for ValueMap");
        return SIO_ERR_JSON_PARSE;
    }
    sio_kv_map_init(out);
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, j) {
        if (!child->string || child->string[0] == '\0') {
            sio_kv_map_free(out);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "State/payload key cannot be empty");
            return SIO_ERR_JSON_PARSE;
        }
        sio_value_t val = sio_value_null();
        const sio_status_t st = sio_value_from_cjson(child, &val, err);
        if (st != SIO_OK) {
            sio_kv_map_free(out);
            return st;
        }
        const sio_status_t set_st = sio_kv_map_set(out, child->string, &val);
        sio_value_free(&val);
        if (set_st != SIO_OK) {
            sio_kv_map_free(out);
            sio_error_set(err, set_st, "Failed inserting JSON key '%s'", child->string);
            return set_st;
        }
    }
    return SIO_OK;
}

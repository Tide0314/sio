#ifndef SIO_VALUE_H
#define SIO_VALUE_H

#include "sio/error.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SIO_VAL_NULL = 0,
    SIO_VAL_BOOL = 1,
    SIO_VAL_INT = 2,
    SIO_VAL_DOUBLE = 3,
    SIO_VAL_STRING = 4
} sio_value_kind_t;

typedef struct {
    sio_value_kind_t kind;
    union {
        bool bool_val;
        int64_t int_val;
        double double_val;
        char *str_val;
    } as;
} sio_value_t;

typedef struct {
    char *key;
    sio_value_t value;
} sio_kv_entry_t;

typedef struct {
    sio_kv_entry_t *items;
    size_t count;
    size_t capacity;
} sio_kv_map_t;

sio_value_t sio_value_null(void);
sio_value_t sio_value_bool(bool b);
sio_value_t sio_value_int(int64_t i);
sio_value_t sio_value_double(double d);
sio_value_t sio_value_string(const char *s);

sio_status_t sio_value_copy(sio_value_t *dst, const sio_value_t *src);
void sio_value_free(sio_value_t *v);

bool sio_value_equals(const sio_value_t *a, const sio_value_t *b);
bool sio_value_as_bool(const sio_value_t *v, bool fallback);
int64_t sio_value_as_int(const sio_value_t *v, int64_t fallback);
double sio_value_as_double(const sio_value_t *v, double fallback);
const char *sio_value_as_string(const sio_value_t *v, const char *fallback);
void sio_value_format(const sio_value_t *v, char *buf, size_t cap);

void sio_kv_map_init(sio_kv_map_t *map);
void sio_kv_map_free(sio_kv_map_t *map);
sio_status_t sio_kv_map_clone(sio_kv_map_t *dst, const sio_kv_map_t *src);
sio_status_t sio_kv_map_set(sio_kv_map_t *map, const char *key, const sio_value_t *val);
sio_status_t sio_kv_map_set_bool(sio_kv_map_t *map, const char *key, bool val);
sio_status_t sio_kv_map_set_int(sio_kv_map_t *map, const char *key, int64_t val);
sio_status_t sio_kv_map_set_double(sio_kv_map_t *map, const char *key, double val);
sio_status_t sio_kv_map_set_string(sio_kv_map_t *map, const char *key, const char *val);
bool sio_kv_map_erase(sio_kv_map_t *map, const char *key);
const sio_value_t *sio_kv_map_find(const sio_kv_map_t *map, const char *key);
bool sio_kv_map_equals(const sio_kv_map_t *a, const sio_kv_map_t *b);

#ifdef __cplusplus
}
#endif

#endif /* SIO_VALUE_H */

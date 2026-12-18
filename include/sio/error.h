#ifndef SIO_ERROR_H
#define SIO_ERROR_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SIO_OK = 0,
    SIO_ERR_INVALID_ARG = 1,
    SIO_ERR_NOT_FOUND = 2,
    SIO_ERR_DUPLICATE_ID = 3,
    SIO_ERR_CYCLE_DETECTED = 4,
    SIO_ERR_CONFLICT = 5,
    SIO_ERR_INVARIANT_FAILED = 6,
    SIO_ERR_RULE_FAILED = 7,
    SIO_ERR_UNDECLARED_WRITE = 8,
    SIO_ERR_JSON_PARSE = 9,
    SIO_ERR_OOM = 10,
    SIO_ERR_REENTRANT = 11,
    SIO_ERR_VERSION_EXHAUSTED = 12,
    SIO_ERR_IO = 13,
    SIO_ERR_CONFIG_MISMATCH = 14
} sio_status_t;

typedef struct {
    sio_status_t code;
    char message[256];
} sio_error_t;

void sio_error_clear(sio_error_t *err);
void sio_error_set(sio_error_t *err, sio_status_t code, const char *fmt, ...);
void sio_free_string(char *s);
void sio_free_string_array(char **arr, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* SIO_ERROR_H */

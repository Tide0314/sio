#ifndef SIO_OUTPUT_H
#define SIO_OUTPUT_H

#include "sio/error.h"
#include "sio/value.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *type;
    sio_kv_map_t payload;
    uint64_t snapshot_version;
    char *produced_by;
} sio_output_t;

typedef void (*sio_output_sink_fn)(const sio_output_t *output, void *user_data);

sio_status_t sio_output_init(
    sio_output_t *output,
    const char *type,
    const sio_kv_map_t *payload,
    uint64_t snapshot_version,
    const char *produced_by);
sio_status_t sio_output_copy(sio_output_t *dst, const sio_output_t *src);
void sio_output_free(sio_output_t *output);
bool sio_output_equals(const sio_output_t *a, const sio_output_t *b);

char *sio_output_to_json_string(const sio_output_t *output, bool pretty, sio_error_t *err);
sio_status_t sio_output_from_json_string(const char *json_text, sio_output_t *out_output, sio_error_t *err);

#ifdef __cplusplus
}
#endif

#endif /* SIO_OUTPUT_H */

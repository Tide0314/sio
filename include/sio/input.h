#ifndef SIO_INPUT_H
#define SIO_INPUT_H

#include "sio/error.h"
#include "sio/snapshot.h"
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
    char *source;
} sio_input_t;

typedef struct {
    const sio_snapshot_t *initial_snapshot;
    sio_input_t *inputs;
    size_t input_count;
    size_t input_capacity;
    /* Empty for a legacy/unbound tape; otherwise the 32-hex config digest
       captured by sio_replay_tape_bind_engine(). */
    char config_digest[33];
} sio_replay_tape_t;

sio_status_t sio_input_init(
    sio_input_t *input,
    const char *type,
    const sio_kv_map_t *payload,
    const char *source);
sio_status_t sio_input_copy(sio_input_t *dst, const sio_input_t *src);
void sio_input_free(sio_input_t *input);
bool sio_input_equals(const sio_input_t *a, const sio_input_t *b);

const sio_value_t *sio_input_param(const sio_input_t *input, const char *key);
bool sio_input_param_bool(const sio_input_t *input, const char *key, bool fallback);
int64_t sio_input_param_int(const sio_input_t *input, const char *key, int64_t fallback);
double sio_input_param_double(const sio_input_t *input, const char *key, double fallback);
const char *sio_input_param_string(const sio_input_t *input, const char *key, const char *fallback);

char *sio_input_to_json_string(const sio_input_t *input, bool pretty, sio_error_t *err);
sio_status_t sio_input_from_json_string(const char *json_text, sio_input_t *out_input, sio_error_t *err);

sio_status_t sio_replay_tape_init(sio_replay_tape_t *tape, const sio_snapshot_t *initial_snapshot);
sio_status_t sio_replay_tape_add_input(sio_replay_tape_t *tape, const sio_input_t *input);
void sio_replay_tape_free(sio_replay_tape_t *tape);

char *sio_replay_tape_to_json_string(const sio_replay_tape_t *tape, bool pretty, sio_error_t *err);
sio_status_t sio_replay_tape_from_json_string(
    const char *json_text,
    sio_replay_tape_t *out_tape,
    sio_error_t *err);

#ifdef __cplusplus
}
#endif

#endif /* SIO_INPUT_H */

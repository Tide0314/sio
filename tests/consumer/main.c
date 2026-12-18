#include "sio/engine.h"

#include <stdio.h>

int main(void) {
    sio_kv_map_t initial;
    sio_kv_map_init(&initial);
    if (sio_kv_map_set_int(&initial, "answer", 42) != SIO_OK) {
        return 1;
    }
    sio_error_t err = {0};
    sio_engine_t *engine = sio_engine_create_from_state(&initial, NULL, &err);
    sio_kv_map_free(&initial);
    if (!engine) {
        fprintf(stderr, "create failed: %s\n", err.message);
        return 1;
    }
    const sio_snapshot_t *snap = sio_engine_snapshot(engine);
    const int ok = snap != NULL && sio_value_as_int(sio_snapshot_find(snap, "answer"), -1) == 42;
    sio_snapshot_release(snap);
    sio_engine_destroy(engine);
    return ok ? 0 : 1;
}

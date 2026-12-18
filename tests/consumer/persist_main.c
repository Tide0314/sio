#include "sio/engine.h"
#include "sio/persist.h"

#include <stdio.h>

int main(void) {
    const char *path = "sio_consumer_checkpoint.bin";
    sio_error_t err = {0};
    sio_engine_t *engine = sio_engine_create(NULL, NULL, &err);
    if (!engine) {
        fprintf(stderr, "create failed: %s\n", err.message);
        return 1;
    }
    const sio_snapshot_t *snap = sio_engine_snapshot(engine);
    const int ok = snap != NULL && sio_persist_save_snapshot(path, snap, &err) == SIO_OK;
    if (!ok) {
        fprintf(stderr, "snapshot save failed: %s\n", err.message);
    }
    sio_snapshot_release(snap);
    sio_engine_destroy(engine);
    (void)remove(path);
    return ok ? 0 : 1;
}

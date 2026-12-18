#ifndef SIO_SMART_LIGHT_WORLD_H
#define SIO_SMART_LIGHT_WORLD_H

#include "sio/config.h"
#include "sio/engine.h"
#include "sio/snapshot.h"

#ifdef __cplusplus
extern "C" {
#endif

const sio_snapshot_t *sio_examples_smart_light_initial_snapshot(sio_error_t *err);
sio_world_config_t *sio_examples_smart_light_config(sio_error_t *err);
sio_engine_t *sio_examples_smart_light_world(sio_error_t *err);

#ifdef __cplusplus
}
#endif

#endif /* SIO_SMART_LIGHT_WORLD_H */

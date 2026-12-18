#include "internal.h"

#include <stdlib.h>
#include <string.h>

sio_status_t sio_input_init(
    sio_input_t *input,
    const char *type,
    const sio_kv_map_t *payload,
    const char *source) {
    if (!input || !type || type[0] == '\0') {
        return SIO_ERR_INVALID_ARG;
    }
    memset(input, 0, sizeof(*input));
    input->type = sio_strdup(type);
    if (!input->type) {
        return SIO_ERR_OOM;
    }
    if (payload) {
        if (sio_kv_map_clone(&input->payload, payload) != SIO_OK) {
            sio_input_free(input);
            return SIO_ERR_OOM;
        }
    } else {
        sio_kv_map_init(&input->payload);
    }
    if (source && source[0] != '\0') {
        input->source = sio_strdup(source);
        if (!input->source) {
            sio_input_free(input);
            return SIO_ERR_OOM;
        }
    }
    return SIO_OK;
}

sio_status_t sio_input_copy(sio_input_t *dst, const sio_input_t *src) {
    if (!dst || !src) {
        return SIO_ERR_INVALID_ARG;
    }
    return sio_input_init(dst, src->type, &src->payload, src->source);
}

void sio_input_free(sio_input_t *input) {
    if (!input) {
        return;
    }
    free(input->type);
    sio_kv_map_free(&input->payload);
    free(input->source);
    memset(input, 0, sizeof(*input));
}

bool sio_input_equals(const sio_input_t *a, const sio_input_t *b) {
    if (!a || !b) {
        return a == b;
    }
    const char *ta = a->type ? a->type : "";
    const char *tb = b->type ? b->type : "";
    const char *sa = a->source ? a->source : "";
    const char *sb = b->source ? b->source : "";
    return strcmp(ta, tb) == 0 && strcmp(sa, sb) == 0 && sio_kv_map_equals(&a->payload, &b->payload);
}

const sio_value_t *sio_input_param(const sio_input_t *input, const char *key) {
    if (!input || !key) {
        return NULL;
    }
    return sio_kv_map_find(&input->payload, key);
}

bool sio_input_param_bool(const sio_input_t *input, const char *key, bool fallback) {
    return sio_value_as_bool(sio_input_param(input, key), fallback);
}

int64_t sio_input_param_int(const sio_input_t *input, const char *key, int64_t fallback) {
    return sio_value_as_int(sio_input_param(input, key), fallback);
}

double sio_input_param_double(const sio_input_t *input, const char *key, double fallback) {
    return sio_value_as_double(sio_input_param(input, key), fallback);
}

const char *sio_input_param_string(const sio_input_t *input, const char *key, const char *fallback) {
    return sio_value_as_string(sio_input_param(input, key), fallback);
}

cJSON *sio_input_to_cjson(const sio_input_t *input) {
    if (!input || !input->type) {
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    cJSON *payload = sio_kv_map_to_cjson(&input->payload);
    if (!payload) {
        cJSON_Delete(root);
        return NULL;
    }
    const bool header_ok =
        cJSON_AddStringToObject(root, "schema", "sio.input.v2") != NULL &&
        cJSON_AddStringToObject(root, "type", input->type) != NULL;
    if (!header_ok) {
        cJSON_Delete(payload);
        cJSON_Delete(root);
        return NULL;
    }
    if (!sio_cjson_add_take(root, "payload", payload)) {
        cJSON_Delete(root);
        return NULL;
    }
    if (input->source && input->source[0] != '\0') {
        if (cJSON_AddStringToObject(root, "source", input->source) == NULL) {
            cJSON_Delete(root);
            return NULL;
        }
    }
    return root;
}

sio_status_t sio_input_from_cjson(const cJSON *j, sio_input_t *out_input, sio_error_t *err) {
    if (!j || !cJSON_IsObject(j) || !out_input) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldInput JSON must be an object");
        return SIO_ERR_JSON_PARSE;
    }
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(j, "schema");
    if (schema) {
        if (!cJSON_IsString(schema) ||
            (strcmp(schema->valuestring, "sio.input.v1") != 0 &&
             strcmp(schema->valuestring, "sio.input.v2") != 0)) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Unsupported WorldInput schema");
            return SIO_ERR_JSON_PARSE;
        }
    }
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(j, "type");
    if (!type || !cJSON_IsString(type) || type->valuestring[0] == '\0') {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldInput JSON requires non-empty string 'type'");
        return SIO_ERR_JSON_PARSE;
    }

    sio_kv_map_t payload;
    sio_kv_map_init(&payload);
    const cJSON *pj = cJSON_GetObjectItemCaseSensitive(j, "payload");
    if (pj && !cJSON_IsNull(pj)) {
        const sio_status_t pst = sio_kv_map_from_cjson(pj, &payload, err);
        if (pst != SIO_OK) {
            return pst;
        }
    }

    const char *src = NULL;
    const cJSON *sj = cJSON_GetObjectItemCaseSensitive(j, "source");
    if (sj && !cJSON_IsNull(sj)) {
        if (!cJSON_IsString(sj)) {
            sio_kv_map_free(&payload);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldInput JSON 'source' must be a string");
            return SIO_ERR_JSON_PARSE;
        }
        src = sj->valuestring;
    }

    const sio_status_t ist = sio_input_init(out_input, type->valuestring, &payload, src);
    sio_kv_map_free(&payload);
    if (ist != SIO_OK) {
        sio_error_set(err, ist, "Failed initializing WorldInput");
    }
    return ist;
}

char *sio_input_to_json_string(const sio_input_t *input, bool pretty, sio_error_t *err) {
    cJSON *root = sio_input_to_cjson(input);
    if (!root) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Failed serializing WorldInput");
        return NULL;
    }
    char *raw = pretty ? cJSON_Print(root) : cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory printing WorldInput JSON");
        return NULL;
    }
    char *copy = sio_strdup(raw);
    cJSON_free(raw);
    if (!copy) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory duplicating WorldInput JSON string");
    }
    return copy;
}

sio_status_t sio_input_from_json_string(const char *json_text, sio_input_t *out_input, sio_error_t *err) {
    if (!json_text || !out_input) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Null argument in sio_input_from_json_string");
        return SIO_ERR_INVALID_ARG;
    }
    if (strlen(json_text) > 4U * 1024U * 1024U) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldInput JSON exceeds 4 MiB limit");
        return SIO_ERR_JSON_PARSE;
    }
    cJSON *root = cJSON_ParseWithOpts(json_text, NULL, true);
    if (!root) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid WorldInput JSON");
        return SIO_ERR_JSON_PARSE;
    }
    const sio_status_t st = sio_input_from_cjson(root, out_input, err);
    cJSON_Delete(root);
    return st;
}

/* ReplayTape */
static bool replay_digest_valid(const char *digest) {
    if (!digest || strlen(digest) != 32U) {
        return false;
    }
    for (size_t i = 0; i < 32U; ++i) {
        const char c = digest[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

sio_status_t sio_replay_tape_init(sio_replay_tape_t *tape, const sio_snapshot_t *initial_snapshot) {
    if (!tape || !initial_snapshot) {
        return SIO_ERR_INVALID_ARG;
    }
    memset(tape, 0, sizeof(*tape));
    tape->initial_snapshot = sio_snapshot_retain(initial_snapshot);
    return SIO_OK;
}

sio_status_t sio_replay_tape_add_input(sio_replay_tape_t *tape, const sio_input_t *input) {
    if (!tape || !input) {
        return SIO_ERR_INVALID_ARG;
    }
    if (tape->input_count == tape->input_capacity) {
        const size_t new_cap = tape->input_capacity == 0 ? 8 : tape->input_capacity * 2;
        sio_input_t *new_arr = (sio_input_t *)realloc(tape->inputs, new_cap * sizeof(sio_input_t));
        if (!new_arr) {
            return SIO_ERR_OOM;
        }
        tape->inputs = new_arr;
        tape->input_capacity = new_cap;
    }
    const sio_status_t st = sio_input_copy(&tape->inputs[tape->input_count], input);
    if (st != SIO_OK) {
        return st;
    }
    tape->input_count++;
    return SIO_OK;
}

void sio_replay_tape_free(sio_replay_tape_t *tape) {
    if (!tape) {
        return;
    }
    sio_snapshot_release(tape->initial_snapshot);
    for (size_t i = 0; i < tape->input_count; ++i) {
        sio_input_free(&tape->inputs[i]);
    }
    free(tape->inputs);
    memset(tape, 0, sizeof(*tape));
}

char *sio_replay_tape_to_json_string(const sio_replay_tape_t *tape, bool pretty, sio_error_t *err) {
    if (!tape || !tape->initial_snapshot) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid ReplayTape");
        return NULL;
    }
    const bool has_digest = tape->config_digest[0] != '\0';
    if (has_digest && !replay_digest_valid(tape->config_digest)) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "ReplayTape config_digest must be 32 lowercase hex digits");
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    cJSON *snap_json = sio_snapshot_to_cjson(tape->initial_snapshot);
    if (!root || !arr || !snap_json) {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        cJSON_Delete(snap_json);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory serializing ReplayTape");
        return NULL;
    }
    if (cJSON_AddStringToObject(root, "schema", "sio.replay.v2") == NULL) {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        cJSON_Delete(snap_json);
        sio_error_set(err, SIO_ERR_OOM, "Failed serializing ReplayTape header");
        return NULL;
    }
    if (has_digest && cJSON_AddStringToObject(root, "config_digest", tape->config_digest) == NULL) {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        cJSON_Delete(snap_json);
        sio_error_set(err, SIO_ERR_OOM, "Failed serializing ReplayTape config digest");
        return NULL;
    }
    if (!sio_cjson_add_take(root, "initial_snapshot", snap_json)) {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        sio_error_set(err, SIO_ERR_OOM, "Failed serializing ReplayTape initial snapshot");
        return NULL;
    }
    if (!sio_cjson_add_take(root, "inputs", arr)) {
        cJSON_Delete(root);
        sio_error_set(err, SIO_ERR_OOM, "Failed serializing ReplayTape inputs");
        return NULL;
    }
    for (size_t i = 0; i < tape->input_count; ++i) {
        cJSON *item = sio_input_to_cjson(&tape->inputs[i]);
        if (!item || !cJSON_AddItemToArray(arr, item)) {
            cJSON_Delete(item);
            cJSON_Delete(root);
            sio_error_set(err, SIO_ERR_OOM, "Failed serializing ReplayTape input");
            return NULL;
        }
    }

    char *raw = pretty ? cJSON_Print(root) : cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory printing ReplayTape JSON");
        return NULL;
    }
    char *copy = sio_strdup(raw);
    cJSON_free(raw);
    if (!copy) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory duplicating ReplayTape JSON string");
    }
    return copy;
}

sio_status_t sio_replay_tape_from_json_string(
    const char *json_text,
    sio_replay_tape_t *out_tape,
    sio_error_t *err) {
    if (!json_text || !out_tape) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Null argument in sio_replay_tape_from_json_string");
        return SIO_ERR_INVALID_ARG;
    }
    if (strlen(json_text) > 4U * 1024U * 1024U) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "ReplayTape JSON exceeds 4 MiB limit");
        return SIO_ERR_JSON_PARSE;
    }
    memset(out_tape, 0, sizeof(*out_tape));

    cJSON *root = cJSON_ParseWithOpts(json_text, NULL, true);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid ReplayTape JSON");
        return SIO_ERR_JSON_PARSE;
    }
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schema");
    if (schema) {
        if (!cJSON_IsString(schema) ||
            (strcmp(schema->valuestring, "sio.replay.v1") != 0 &&
             strcmp(schema->valuestring, "sio.replay.v2") != 0)) {
            cJSON_Delete(root);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Unsupported ReplayTape schema");
            return SIO_ERR_JSON_PARSE;
        }
    }
    char parsed_digest[33] = {0};
    const cJSON *digest_j = cJSON_GetObjectItemCaseSensitive(root, "config_digest");
    if (digest_j) {
        if (!cJSON_IsString(digest_j) || !replay_digest_valid(digest_j->valuestring)) {
            cJSON_Delete(root);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "ReplayTape 'config_digest' must be 32 lowercase hex digits");
            return SIO_ERR_JSON_PARSE;
        }
        memcpy(parsed_digest, digest_j->valuestring, 33);
    }
    const cJSON *snap_j = cJSON_GetObjectItemCaseSensitive(root, "initial_snapshot");
    const cJSON *inputs_j = cJSON_GetObjectItemCaseSensitive(root, "inputs");
    if (!snap_j || !inputs_j || !cJSON_IsArray(inputs_j)) {
        cJSON_Delete(root);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "ReplayTape JSON requires 'initial_snapshot' and array 'inputs'");
        return SIO_ERR_JSON_PARSE;
    }

    const sio_snapshot_t *snap = NULL;
    sio_status_t st = sio_snapshot_from_cjson(snap_j, &snap, err);
    if (st != SIO_OK) {
        cJSON_Delete(root);
        return st;
    }
    st = sio_replay_tape_init(out_tape, snap);
    sio_snapshot_release(snap);
    if (st != SIO_OK) {
        cJSON_Delete(root);
        return st;
    }
    memcpy(out_tape->config_digest, parsed_digest, sizeof(parsed_digest));

    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, inputs_j) {
        sio_input_t in;
        st = sio_input_from_cjson(item, &in, err);
        if (st != SIO_OK) {
            sio_replay_tape_free(out_tape);
            cJSON_Delete(root);
            return st;
        }
        st = sio_replay_tape_add_input(out_tape, &in);
        sio_input_free(&in);
        if (st != SIO_OK) {
            sio_replay_tape_free(out_tape);
            cJSON_Delete(root);
            return st;
        }
    }

    cJSON_Delete(root);
    return SIO_OK;
}

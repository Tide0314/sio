#include "internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

sio_status_t sio_output_init(
    sio_output_t *output,
    const char *type,
    const sio_kv_map_t *payload,
    uint64_t snapshot_version,
    const char *produced_by) {
    if (!output || !type || type[0] == '\0') {
        return SIO_ERR_INVALID_ARG;
    }
    memset(output, 0, sizeof(*output));
    output->type = sio_strdup(type);
    if (!output->type) {
        return SIO_ERR_OOM;
    }
    if (payload) {
        if (sio_kv_map_clone(&output->payload, payload) != SIO_OK) {
            sio_output_free(output);
            return SIO_ERR_OOM;
        }
    } else {
        sio_kv_map_init(&output->payload);
    }
    output->snapshot_version = snapshot_version;
    if (produced_by && produced_by[0] != '\0') {
        output->produced_by = sio_strdup(produced_by);
        if (!output->produced_by) {
            sio_output_free(output);
            return SIO_ERR_OOM;
        }
    }
    return SIO_OK;
}

sio_status_t sio_output_copy(sio_output_t *dst, const sio_output_t *src) {
    if (!dst || !src) {
        return SIO_ERR_INVALID_ARG;
    }
    return sio_output_init(dst, src->type, &src->payload, src->snapshot_version, src->produced_by);
}

void sio_output_free(sio_output_t *output) {
    if (!output) {
        return;
    }
    free(output->type);
    sio_kv_map_free(&output->payload);
    free(output->produced_by);
    memset(output, 0, sizeof(*output));
}

bool sio_output_equals(const sio_output_t *a, const sio_output_t *b) {
    if (!a || !b) {
        return a == b;
    }
    const char *ta = a->type ? a->type : "";
    const char *tb = b->type ? b->type : "";
    const char *pa = a->produced_by ? a->produced_by : "";
    const char *pb = b->produced_by ? b->produced_by : "";
    return a->snapshot_version == b->snapshot_version && strcmp(ta, tb) == 0 &&
           strcmp(pa, pb) == 0 && sio_kv_map_equals(&a->payload, &b->payload);
}

cJSON *sio_output_to_cjson(const sio_output_t *output) {
    if (!output || !output->type) {
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    cJSON *payload = sio_kv_map_to_cjson(&output->payload);
    if (!payload) {
        cJSON_Delete(root);
        return NULL;
    }
    char version_buf[32];
    snprintf(version_buf, sizeof(version_buf), "%llu",
             (unsigned long long)output->snapshot_version);
    const bool header_ok =
        cJSON_AddStringToObject(root, "schema", "sio.output.v2") != NULL &&
        cJSON_AddStringToObject(root, "type", output->type) != NULL &&
        cJSON_AddStringToObject(root, "snapshot_version", version_buf) != NULL;
    if (!header_ok) {
        cJSON_Delete(payload);
        cJSON_Delete(root);
        return NULL;
    }
    if (!sio_cjson_add_take(root, "payload", payload)) {
        cJSON_Delete(root);
        return NULL;
    }
    if (output->produced_by && output->produced_by[0] != '\0') {
        if (cJSON_AddStringToObject(root, "produced_by", output->produced_by) == NULL) {
            cJSON_Delete(root);
            return NULL;
        }
    }
    return root;
}

sio_status_t sio_output_from_cjson(const cJSON *j, sio_output_t *out_output, sio_error_t *err) {
    if (!j || !cJSON_IsObject(j) || !out_output) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldOutput JSON must be an object");
        return SIO_ERR_JSON_PARSE;
    }
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(j, "schema");
    if (schema) {
        if (!cJSON_IsString(schema) ||
            (strcmp(schema->valuestring, "sio.output.v1") != 0 &&
             strcmp(schema->valuestring, "sio.output.v2") != 0)) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Unsupported WorldOutput schema");
            return SIO_ERR_JSON_PARSE;
        }
    }
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(j, "type");
    if (!type || !cJSON_IsString(type) || type->valuestring[0] == '\0') {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldOutput JSON requires non-empty string 'type'");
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

    uint64_t ver = 0;
    const cJSON *vj = cJSON_GetObjectItemCaseSensitive(j, "snapshot_version");
    if (vj && !cJSON_IsNull(vj)) {
        if (!sio_u64_from_cjson(vj, &ver)) {
            sio_kv_map_free(&payload);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldOutput 'snapshot_version' must be a non-negative integer");
            return SIO_ERR_JSON_PARSE;
        }
    }

    const char *by = NULL;
    const cJSON *bj = cJSON_GetObjectItemCaseSensitive(j, "produced_by");
    if (bj && !cJSON_IsNull(bj)) {
        if (!cJSON_IsString(bj)) {
            sio_kv_map_free(&payload);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldOutput 'produced_by' must be a string");
            return SIO_ERR_JSON_PARSE;
        }
        by = bj->valuestring;
    }

    const sio_status_t st = sio_output_init(out_output, type->valuestring, &payload, ver, by);
    sio_kv_map_free(&payload);
    return st;
}

char *sio_output_to_json_string(const sio_output_t *output, bool pretty, sio_error_t *err) {
    cJSON *root = sio_output_to_cjson(output);
    if (!root) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Failed serializing WorldOutput");
        return NULL;
    }
    char *raw = pretty ? cJSON_Print(root) : cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory printing WorldOutput JSON");
        return NULL;
    }
    char *copy = sio_strdup(raw);
    cJSON_free(raw);
    if (!copy) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory duplicating WorldOutput JSON string");
    }
    return copy;
}

sio_status_t sio_output_from_json_string(const char *json_text, sio_output_t *out_output, sio_error_t *err) {
    if (!json_text || !out_output) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Null argument in sio_output_from_json_string");
        return SIO_ERR_INVALID_ARG;
    }
    if (strlen(json_text) > 4U * 1024U * 1024U) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldOutput JSON exceeds 4 MiB limit");
        return SIO_ERR_JSON_PARSE;
    }
    cJSON *root = cJSON_ParseWithOpts(json_text, NULL, true);
    if (!root) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid WorldOutput JSON");
        return SIO_ERR_JSON_PARSE;
    }
    const sio_status_t st = sio_output_from_cjson(root, out_output, err);
    cJSON_Delete(root);
    return st;
}

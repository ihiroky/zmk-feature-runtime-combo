/*
 * Copyright (c) 2026 cormoran
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <pb_decode.h>
#include <pb_encode.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <drivers/behavior.h>
#include <zmk/matrix.h>
#include <zmk/studio/core.h>
#include <zmk/studio/custom.h>

#include <cormoran/runtime_combo/runtime_combo.h>
#include <cormoran/runtime_combo/runtime_combo.pb.h>
#include <cormoran/zmk/custom_settings.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

static bool runtime_combo_rpc_handle_request(const zmk_custom_CallRequest *raw_request,
                                             pb_callback_t *encode_response);

static struct zmk_rpc_custom_subsystem_meta runtime_combo_meta = {
    ZMK_RPC_CUSTOM_SUBSYSTEM_UI_URLS("https://cormoran.github.io/zmk-feature-runtime-combo/"),
    .security = ZMK_STUDIO_RPC_HANDLER_UNSECURED,
};

ZMK_RPC_CUSTOM_SUBSYSTEM(cormoran__runtime_combo, &runtime_combo_meta,
                         runtime_combo_rpc_handle_request);

ZMK_RPC_CUSTOM_SUBSYSTEM_RESPONSE_BUFFER(cormoran__runtime_combo, cormoran_runtime_combo_Response);

BUILD_ASSERT(cormoran_runtime_combo_Request_size <=
                 CONFIG_ZMK_STUDIO_RPC_CUSTOM_SUBSYSTEM_REQUEST_PAYLOAD_MAX_BYTES,
             "The largest request must fit the Studio custom request payload");

#define API_VERSION 1

/* Shorthand for cormoran_runtime_combo_ErrorCode_ERROR_CODE_*. */
#define ERROR_CODE(name) cormoran_runtime_combo_ErrorCode_ERROR_CODE_##name

static void set_error(cormoran_runtime_combo_Response *resp, cormoran_runtime_combo_ErrorCode code,
                      const char *message) {
    cormoran_runtime_combo_ErrorResponse err = cormoran_runtime_combo_ErrorResponse_init_zero;
    err.code = code;
    snprintf(err.message, sizeof(err.message), "%s", message);
    resp->which_response_type = cormoran_runtime_combo_Response_error_tag;
    resp->response_type.error = err;
}

static void set_errno_error(cormoran_runtime_combo_Response *resp, const char *op, int err) {
    cormoran_runtime_combo_ErrorResponse error = cormoran_runtime_combo_ErrorResponse_init_zero;
    switch (err) {
    case -EINVAL:
    case -ERANGE:
    case -ENODEV:
    case -ENOENT:
        error.code = ERROR_CODE(INVALID_ARGUMENT);
        break;
    case -ENOTSUP:
        error.code = ERROR_CODE(UNSUPPORTED);
        break;
    default:
        error.code = ERROR_CODE(UNSPECIFIED);
    }
    snprintf(error.message, sizeof(error.message), "%s failed: %d", op, err);
    resp->which_response_type = cormoran_runtime_combo_Response_error_tag;
    resp->response_type.error = error;
}

static cormoran_runtime_combo_SlowReleaseOverride
slow_release_override_to_proto(enum zmk_runtime_combo_slow_release_override value) {
    switch (value) {
    case ZMK_RUNTIME_COMBO_SLOW_RELEASE_ON:
        return cormoran_runtime_combo_SlowReleaseOverride_SLOW_RELEASE_OVERRIDE_ON;
    case ZMK_RUNTIME_COMBO_SLOW_RELEASE_OFF:
        return cormoran_runtime_combo_SlowReleaseOverride_SLOW_RELEASE_OVERRIDE_OFF;
    default:
        return cormoran_runtime_combo_SlowReleaseOverride_SLOW_RELEASE_OVERRIDE_INHERIT;
    }
}

static enum zmk_runtime_combo_slow_release_override
slow_release_override_from_proto(cormoran_runtime_combo_SlowReleaseOverride value) {
    switch (value) {
    case cormoran_runtime_combo_SlowReleaseOverride_SLOW_RELEASE_OVERRIDE_ON:
        return ZMK_RUNTIME_COMBO_SLOW_RELEASE_ON;
    case cormoran_runtime_combo_SlowReleaseOverride_SLOW_RELEASE_OVERRIDE_OFF:
        return ZMK_RUNTIME_COMBO_SLOW_RELEASE_OFF;
    default:
        return ZMK_RUNTIME_COMBO_SLOW_RELEASE_INHERIT;
    }
}

static cormoran_runtime_combo_ComboSource combo_source(uint32_t index) {
    bool has_default = zmk_runtime_combo_has_default(index);
    bool has_override = zmk_runtime_combo_has_override(index);
    if (has_default && has_override) {
        return cormoran_runtime_combo_ComboSource_COMBO_SOURCE_OVERRIDDEN;
    }
    if (has_default) {
        return cormoran_runtime_combo_ComboSource_COMBO_SOURCE_DEFAULT;
    }
    if (has_override) {
        return cormoran_runtime_combo_ComboSource_COMBO_SOURCE_RUNTIME;
    }
    return cormoran_runtime_combo_ComboSource_COMBO_SOURCE_EMPTY;
}

static void combo_to_message(uint32_t index, const struct zmk_runtime_combo_config *combo,
                             cormoran_runtime_combo_Combo *message) {
    *message = (cormoran_runtime_combo_Combo)cormoran_runtime_combo_Combo_init_zero;
    message->index = index;
    message->enabled = combo->enabled;
    message->layer_mask = combo->layer_mask;
    message->key_positions_count = combo->key_position_len;
    for (uint8_t i = 0; i < combo->key_position_len; i++) {
        message->key_positions[i] = combo->key_positions[i];
    }
    message->timeout_ms = combo->timeout_ms;
    message->require_prior_idle_ms = combo->require_prior_idle_ms;
    message->slow_release_override = slow_release_override_to_proto(combo->slow_release_override);
    message->source = combo_source(index);

    zmk_runtime_combo_read_name(index, message->name, sizeof(message->name));

    message->has_behavior = true;
    if (combo->behavior.behavior_dev) {
        message->behavior.behavior_id = zmk_behavior_get_local_id(combo->behavior.behavior_dev);
        message->behavior.param1 = combo->behavior.param1;
        message->behavior.param2 = combo->behavior.param2;
    }
}

static int fill_combo_message(uint32_t index, cormoran_runtime_combo_Combo *message) {
    struct zmk_runtime_combo_config combo;
    int ret = zmk_runtime_combo_read(index, &combo);
    if (ret < 0) {
        return ret;
    }
    combo_to_message(index, &combo, message);
    return 0;
}

/* Studio handles one request through transmission before starting the next.
 * A local firmware write can still occur between nanopb's sizing and output
 * passes. Reject a stale list instead of mixing two revisions in one frame. */
static atomic_t combo_revision;

static int on_setting_changed(const zmk_event_t *eh) {
    const struct zmk_custom_setting_changed *ev = as_zmk_custom_setting_changed(eh);
    if (ev && ev->setting &&
        strcmp(ev->setting->custom_subsystem_id, ZMK_RUNTIME_COMBO_SUBSYSTEM_ID) == 0) {
        atomic_inc(&combo_revision);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(runtime_combo_list, on_setting_changed);
ZMK_SUBSCRIPTION(runtime_combo_list, zmk_custom_setting_changed);

struct combo_list {
    atomic_val_t revision;
    uint8_t count;
    uint8_t indices[CONFIG_ZMK_RUNTIME_COMBO_MAX_COMBOS];
};

static bool encode_combos(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    const struct combo_list *list = *arg;
    for (uint8_t i = 0; i < list->count; i++) {
        cormoran_runtime_combo_Combo combo;
        if (fill_combo_message(list->indices[i], &combo) < 0 ||
            list->revision != atomic_get(&combo_revision) ||
            !pb_encode_tag_for_field(stream, field) ||
            !pb_encode_submessage(stream, cormoran_runtime_combo_Combo_fields, &combo)) {
            return false;
        }
    }
    return list->revision == atomic_get(&combo_revision);
}

static int handle_list_combos(cormoran_runtime_combo_Response *resp) {
    /* Capture only the visible indices. Check each record before committing
     * to a list response so malformed data still yields the usual RPC error.
     * The callback runs after this handler returns and may run repeatedly. */
    static struct combo_list list;
    list.revision = atomic_get(&combo_revision);
    list.count = 0;
    uint32_t count = MIN(zmk_runtime_combo_count(), zmk_runtime_combo_max_count());
    for (uint32_t i = 0; i < count; i++) {
        struct zmk_runtime_combo_config combo;
        int ret = zmk_runtime_combo_read(i, &combo);
        if (ret == -ENOENT) {
            continue;
        }
        if (ret < 0) {
            return ret;
        }
        list.indices[list.count++] = i;
    }
    if (list.revision != atomic_get(&combo_revision)) {
        return -EAGAIN;
    }

    resp->which_response_type = cormoran_runtime_combo_Response_list_combos_tag;
    resp->response_type.list_combos.combos =
        (pb_callback_t){.funcs.encode = encode_combos, .arg = &list};
    return 0;
}

/* Read a slot for GetCombo and ApplyCombo, which also work on unused slots and on
 * stored combos that cannot run. */
static void read_slot(uint32_t index, struct zmk_runtime_combo_config *combo) {
    *combo = (struct zmk_runtime_combo_config){0};
    int ret = zmk_runtime_combo_read(index, combo);
    if (ret == -EINVAL || zmk_runtime_combo_is_deleted(index)) {
        *combo = (struct zmk_runtime_combo_config){0};
    } else if (ret < 0) {
        /* Only the behavior is missing. */
        combo->behavior = (struct zmk_behavior_binding){0};
    }
}

static void describe_combo(uint32_t index, cormoran_runtime_combo_Response *resp) {
    struct zmk_runtime_combo_config combo;
    read_slot(index, &combo);

    resp->which_response_type = cormoran_runtime_combo_Response_get_combo_tag;
    cormoran_runtime_combo_GetComboResponse *result = &resp->response_type.get_combo;
    result->has_combo = true;
    combo_to_message(index, &combo, &result->combo);
    if (zmk_runtime_combo_is_deleted(index) && !zmk_runtime_combo_has_default(index)) {
        result->combo.source = cormoran_runtime_combo_ComboSource_COMBO_SOURCE_EMPTY;
    }
    result->combo.revision = zmk_runtime_combo_revision(index);
    result->combo.unsaved = zmk_runtime_combo_has_unsaved(index);
}

static int handle_get_combo(const cormoran_runtime_combo_GetComboRequest *req,
                            cormoran_runtime_combo_Response *resp) {
    if (req->index >= zmk_runtime_combo_max_count()) {
        return -EINVAL;
    }
    describe_combo(req->index, resp);
    return 0;
}

static bool valid_positions(const uint16_t *positions, size_t count) {
    if (count < 2 || count > CONFIG_ZMK_RUNTIME_COMBO_MAX_POSITIONS_PER_COMBO) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (positions[i] >= ZMK_KEYMAP_LEN) {
            return false;
        }
        for (size_t j = 0; j < i; j++) {
            if (positions[i] == positions[j]) {
                return false;
            }
        }
    }
    return true;
}

/* Overwrite the given fields. Returns false if the result is not a valid combo. */
static bool merge_combo(const cormoran_runtime_combo_ApplyComboRequest *req,
                        struct zmk_runtime_combo_config *combo) {
    if (combo->key_position_len == 0) {
        combo->enabled = true;
    }
    if (req->key_positions_count > 0) {
        if (!valid_positions(req->key_positions, req->key_positions_count)) {
            return false;
        }
        combo->key_position_len = req->key_positions_count;
        for (size_t i = 0; i < req->key_positions_count; i++) {
            combo->key_positions[i] = req->key_positions[i];
        }
    }
    if (req->has_behavior) {
        combo->behavior = (struct zmk_behavior_binding){
            .behavior_dev =
                req->behavior.behavior_id > UINT16_MAX
                    ? NULL
                    : zmk_behavior_find_behavior_name_from_local_id(req->behavior.behavior_id),
            .param1 = req->behavior.param1,
            .param2 = req->behavior.param2,
        };
    }
    if (req->has_layer_mask) {
        combo->layer_mask = req->layer_mask;
    }
    if (req->has_enabled) {
        combo->enabled = req->enabled;
    }
    if (req->has_timeout_ms) {
        combo->timeout_ms = req->timeout_ms;
    }
    if (req->has_require_prior_idle_ms) {
        combo->require_prior_idle_ms = req->require_prior_idle_ms;
    }
    if (req->has_slow_release_override) {
        if (req->slow_release_override > _cormoran_runtime_combo_SlowReleaseOverride_MAX) {
            return false;
        }
        combo->slow_release_override = slow_release_override_from_proto(req->slow_release_override);
    }
    return combo->key_position_len > 0 && combo->behavior.behavior_dev &&
           zmk_behavior_validate_binding(&combo->behavior) == 0;
}

static void handle_apply_combo(const cormoran_runtime_combo_ApplyComboRequest *req,
                               cormoran_runtime_combo_Response *resp) {
    struct zmk_runtime_combo_config combo;
    bool valid = req->index < zmk_runtime_combo_max_count();
    if (valid && req->reset) {
        valid = !(req->key_positions_count > 0 || req->has_behavior || req->has_layer_mask ||
                  req->has_enabled || req->has_timeout_ms || req->has_require_prior_idle_ms ||
                  req->has_slow_release_override || req->has_name);
    } else if (valid) {
        read_slot(req->index, &combo);
        valid = merge_combo(req, &combo);
    }
    if (!valid) {
        set_error(resp, ERROR_CODE(INVALID_ARGUMENT), "Invalid combo");
        return;
    }
    if (zmk_runtime_combo_has_unsaved(req->index)) {
        set_error(resp, ERROR_CODE(UNSAVED_CHANGES), "Save or discard the unsaved changes first");
        return;
    }
    if (req->has_expected_revision &&
        req->expected_revision != zmk_runtime_combo_revision(req->index)) {
        set_error(resp, ERROR_CODE(CONFLICT), "The combo changed since it was read");
        return;
    }

    switch (zmk_runtime_combo_store(req->index, req->reset ? NULL : &combo,
                                    req->has_name ? req->name : NULL)) {
    case 0:
        describe_combo(req->index, resp);
        break;
    case -EIO:
        set_error(resp, ERROR_CODE(STORAGE_FAILED), "Failed to store the combo");
        break;
    case -ENOTRECOVERABLE:
        set_error(resp, ERROR_CODE(STATE_UNKNOWN), "Only a part of the combo was stored");
        break;
    default:
        set_error(resp, ERROR_CODE(INVALID_ARGUMENT), "Invalid combo");
    }
}

static int request_to_combo(const cormoran_runtime_combo_SetComboRequest *req,
                            struct zmk_runtime_combo_config *combo) {
    if (req->index >= zmk_runtime_combo_max_count() || req->key_positions_count < 2 ||
        req->key_positions_count > CONFIG_ZMK_RUNTIME_COMBO_MAX_POSITIONS_PER_COMBO ||
        !req->has_behavior || req->behavior.behavior_id > UINT16_MAX ||
        req->timeout_ms > UINT16_MAX || req->require_prior_idle_ms > UINT16_MAX) {
        return -EINVAL;
    }

    const char *behavior_name =
        zmk_behavior_find_behavior_name_from_local_id(req->behavior.behavior_id);
    if (!behavior_name) {
        return -ENODEV;
    }

    *combo = (struct zmk_runtime_combo_config){
        .enabled = req->enabled,
        .key_position_len = req->key_positions_count,
        .layer_mask = req->layer_mask,
        .behavior =
            {
                .behavior_dev = behavior_name,
                .param1 = req->behavior.param1,
                .param2 = req->behavior.param2,
            },
        .timeout_ms = req->timeout_ms,
        .require_prior_idle_ms = req->require_prior_idle_ms,
        .slow_release_override = slow_release_override_from_proto(req->slow_release_override),
    };

    for (uint8_t i = 0; i < req->key_positions_count; i++) {
        if (req->key_positions[i] > UINT16_MAX) {
            return -ERANGE;
        }
        combo->key_positions[i] = req->key_positions[i];
    }
    return 0;
}

static const char *const global_keys[] = {
    ZMK_RUNTIME_COMBO_TIMEOUT_MS_KEY,
    ZMK_RUNTIME_COMBO_SLOW_RELEASE_KEY,
    ZMK_RUNTIME_COMBO_REQUIRE_PRIOR_IDLE_MS_KEY,
};

static const struct zmk_custom_setting *global_setting(size_t i) {
    return zmk_custom_setting_find(ZMK_RUNTIME_COMBO_SUBSYSTEM_ID, global_keys[i]);
}

static int handle_get_global_settings(cormoran_runtime_combo_Response *resp) {
    struct zmk_runtime_combo_global_settings settings;
    int ret = zmk_runtime_combo_read_global_settings(&settings);
    if (ret < 0) {
        return ret;
    }

    cormoran_runtime_combo_GetGlobalSettingsResponse result =
        cormoran_runtime_combo_GetGlobalSettingsResponse_init_zero;
    result.has_settings = true;
    result.settings.timeout_ms = settings.timeout_ms;
    result.settings.slow_release = settings.slow_release;
    result.settings.max_combo = settings.max_combo;
    result.settings.require_prior_idle_ms = settings.require_prior_idle_ms;
    result.settings.api_version = API_VERSION;
    uint8_t data[5];
    sys_put_le16(settings.timeout_ms, data);
    sys_put_le16(settings.require_prior_idle_ms, data + 2);
    data[4] = settings.slow_release;
    result.settings.revision = crc32_ieee(data, sizeof(data));
    for (size_t i = 0; i < ARRAY_SIZE(global_keys); i++) {
        result.settings.unsaved |= zmk_custom_setting_has_unsaved_value(global_setting(i));
    }

    resp->which_response_type = cormoran_runtime_combo_Response_get_global_settings_tag;
    resp->response_type.get_global_settings = result;
    return 0;
}

static int write_global(size_t i, const struct zmk_runtime_combo_global_settings *settings) {
    int ret;
    switch (i) {
    case 0:
        ret = zmk_runtime_combo_write_timeout_ms(settings->timeout_ms, true);
        break;
    case 1:
        ret = zmk_runtime_combo_write_slow_release(settings->slow_release, true);
        break;
    default:
        ret = zmk_runtime_combo_write_require_prior_idle_ms(settings->require_prior_idle_ms, true);
    }
    if (ret < 0) {
        /* The write leaves the new value in RAM. */
        zmk_custom_setting_discard(global_setting(i));
    }
    return ret;
}

static void
handle_apply_global_settings(const cormoran_runtime_combo_ApplyGlobalSettingsRequest *req,
                             cormoran_runtime_combo_Response *resp) {
    struct zmk_runtime_combo_global_settings old;
    /* This is also the answer if nothing has to change. */
    if (zmk_runtime_combo_read_global_settings(&old) < 0 || handle_get_global_settings(resp) < 0) {
        set_error(resp, ERROR_CODE(UNSPECIFIED), "Failed to read the settings");
        return;
    }
    const cormoran_runtime_combo_GlobalSettings *current =
        &resp->response_type.get_global_settings.settings;
    if ((req->has_timeout_ms && (req->timeout_ms == 0 || req->timeout_ms > UINT16_MAX)) ||
        (req->has_require_prior_idle_ms && req->require_prior_idle_ms > UINT16_MAX)) {
        set_error(resp, ERROR_CODE(INVALID_ARGUMENT), "A value is out of range");
        return;
    }
    if (current->unsaved) {
        set_error(resp, ERROR_CODE(UNSAVED_CHANGES), "Save or discard the unsaved changes first");
        return;
    }
    if (req->has_expected_revision && req->expected_revision != current->revision) {
        set_error(resp, ERROR_CODE(CONFLICT), "The settings changed since they were read");
        return;
    }

    struct zmk_runtime_combo_global_settings new = old;
    if (req->has_timeout_ms) {
        new.timeout_ms = req->timeout_ms;
    }
    if (req->has_slow_release) {
        new.slow_release = req->slow_release;
    }
    if (req->has_require_prior_idle_ms) {
        new.require_prior_idle_ms = req->require_prior_idle_ms;
    }
    const bool changed[] = {
        new.timeout_ms != old.timeout_ms,
        new.slow_release != old.slow_release,
        new.require_prior_idle_ms != old.require_prior_idle_ms,
    };
    BUILD_ASSERT(ARRAY_SIZE(changed) == ARRAY_SIZE(global_keys));
    for (size_t i = 0; i < ARRAY_SIZE(changed); i++) {
        if (!changed[i] || write_global(i, &new) == 0) {
            continue;
        }
        bool restored = true;
        while (i-- > 0) {
            restored &= !changed[i] || write_global(i, &old) == 0;
        }
        /* Key events may have cached a value between the write and the discard. */
        zmk_runtime_combo_invalidate_cache();
        set_error(resp, restored ? ERROR_CODE(STORAGE_FAILED) : ERROR_CODE(STATE_UNKNOWN),
                  restored ? "Failed to store the settings"
                           : "Only some of the settings were stored");
        return;
    }
    if (handle_get_global_settings(resp) < 0) {
        set_error(resp, ERROR_CODE(STATE_UNKNOWN), "Failed to read the stored settings");
    }
}

static void set_status(cormoran_runtime_combo_Response *resp, const char *message,
                       uint32_t affected_count) {
    cormoran_runtime_combo_StatusResponse status = cormoran_runtime_combo_StatusResponse_init_zero;
    status.affected_count = affected_count;
    snprintf(status.message, sizeof(status.message), "%s", message);
    resp->which_response_type = cormoran_runtime_combo_Response_status_tag;
    resp->response_type.status = status;
}

static int handle_set_combo(const cormoran_runtime_combo_SetComboRequest *req,
                            cormoran_runtime_combo_Response *resp) {
    struct zmk_runtime_combo_config combo;
    int ret = request_to_combo(req, &combo);
    if (ret < 0) {
        return ret;
    }

    ret = zmk_runtime_combo_write(req->index, &combo, req->persist);
    if (ret < 0) {
        return ret;
    }

    set_status(resp, "Combo written", 1);
    return 0;
}

static int handle_set_combo_name(const cormoran_runtime_combo_SetComboNameRequest *req,
                                 cormoran_runtime_combo_Response *resp) {
    int ret = zmk_runtime_combo_write_name(req->index, req->name, req->persist);
    if (ret < 0) {
        return ret;
    }

    set_status(resp, "Combo name written", 1);
    return 0;
}

static int handle_delete_combo(const cormoran_runtime_combo_DeleteComboRequest *req,
                               cormoran_runtime_combo_Response *resp) {
    int ret = zmk_runtime_combo_delete(req->index, req->persist);
    if (ret < 0) {
        return ret;
    }

    set_status(resp, "Combo deleted", 1);
    return 0;
}

static int handle_set_timeout_ms(const cormoran_runtime_combo_SetTimeoutMsRequest *req,
                                 cormoran_runtime_combo_Response *resp) {
    if (req->timeout_ms == 0 || req->timeout_ms > UINT16_MAX) {
        return -EINVAL;
    }

    int ret = zmk_runtime_combo_write_timeout_ms((uint16_t)req->timeout_ms, req->persist);
    if (ret < 0) {
        return ret;
    }

    set_status(resp, "Runtime combo timeout written", 1);
    return 0;
}

static int handle_set_slow_release(const cormoran_runtime_combo_SetSlowReleaseRequest *req,
                                   cormoran_runtime_combo_Response *resp) {
    int ret = zmk_runtime_combo_write_slow_release(req->slow_release, req->persist);
    if (ret < 0) {
        return ret;
    }

    set_status(resp, "Runtime combo slow release written", 1);
    return 0;
}

static int
handle_set_require_prior_idle_ms(const cormoran_runtime_combo_SetRequirePriorIdleMsRequest *req,
                                 cormoran_runtime_combo_Response *resp) {
    if (req->require_prior_idle_ms > UINT16_MAX) {
        return -EINVAL;
    }

    int ret = zmk_runtime_combo_write_require_prior_idle_ms((uint16_t)req->require_prior_idle_ms,
                                                            req->persist);
    if (ret < 0) {
        return ret;
    }

    set_status(resp, "Runtime combo require-prior-idle written", 1);
    return 0;
}

static int handle_reset_combo(const cormoran_runtime_combo_ResetComboRequest *req,
                              cormoran_runtime_combo_Response *resp) {
    int ret = zmk_runtime_combo_reset(req->index);
    if (ret < 0) {
        return ret;
    }

    set_status(resp, "Combo reset to default", 1);
    return 0;
}

static int handle_save(cormoran_runtime_combo_Response *resp) {
    uint32_t affected_count = 0;
    int ret =
        zmk_custom_settings_save_scope(ZMK_RUNTIME_COMBO_SUBSYSTEM_ID, NULL, NULL, &affected_count);
    /* save_scope() doesn't itself change any in-memory value, but the
     * decoded-combo cache is rebuilt here too for the same reason as
     * discard: neither operation runs through
     * zmk_runtime_combo_write()/reset(), so the cache would otherwise never
     * learn about it. */
    zmk_runtime_combo_invalidate_cache();
    if (ret < 0) {
        return ret;
    }

    set_status(resp, "Runtime combo settings saved", affected_count);
    return 0;
}

static int handle_discard(cormoran_runtime_combo_Response *resp) {
    uint32_t affected_count = 0;
    int ret = zmk_custom_settings_discard_scope(ZMK_RUNTIME_COMBO_SUBSYSTEM_ID, NULL, NULL,
                                                &affected_count);
    zmk_runtime_combo_invalidate_cache();
    if (ret < 0) {
        return ret;
    }

    set_status(resp, "Runtime combo settings discarded", affected_count);
    return 0;
}

static bool request_requires_unlock(pb_size_t which_request_type) {
    switch (which_request_type) {
    case cormoran_runtime_combo_Request_list_combos_tag:
    case cormoran_runtime_combo_Request_get_combo_tag:
    case cormoran_runtime_combo_Request_get_global_settings_tag:
        return false;
    default:
        return true;
    }
}

static bool runtime_combo_rpc_handle_request(const zmk_custom_CallRequest *raw_request,
                                             pb_callback_t *encode_response) {
    cormoran_runtime_combo_Response *resp =
        ZMK_RPC_CUSTOM_SUBSYSTEM_RESPONSE_BUFFER_ALLOCATE(cormoran__runtime_combo, encode_response);
    if (!resp) {
        return false;
    }

    cormoran_runtime_combo_Request req = cormoran_runtime_combo_Request_init_zero;
    pb_istream_t req_stream =
        pb_istream_from_buffer(raw_request->payload.bytes, raw_request->payload.size);

    if (!pb_decode(&req_stream, cormoran_runtime_combo_Request_fields, &req)) {
        LOG_WRN("Failed to decode runtime combo request: %s", PB_GET_ERROR(&req_stream));
        set_error(resp, ERROR_CODE(INVALID_ARGUMENT), "Failed to decode request");
        return true;
    }

    if (request_requires_unlock(req.which_request_type) &&
        zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED) {
        set_error(resp, ERROR_CODE(LOCKED), "Studio must be unlocked to change combos");
        return true;
    }

    int ret = 0;
    switch (req.which_request_type) {
    case cormoran_runtime_combo_Request_list_combos_tag:
        ret = handle_list_combos(resp);
        break;
    case cormoran_runtime_combo_Request_get_combo_tag:
        ret = handle_get_combo(&req.request_type.get_combo, resp);
        break;
    case cormoran_runtime_combo_Request_set_combo_tag:
        ret = handle_set_combo(&req.request_type.set_combo, resp);
        break;
    case cormoran_runtime_combo_Request_set_combo_name_tag:
        ret = handle_set_combo_name(&req.request_type.set_combo_name, resp);
        break;
    case cormoran_runtime_combo_Request_delete_combo_tag:
        ret = handle_delete_combo(&req.request_type.delete_combo, resp);
        break;
    case cormoran_runtime_combo_Request_get_global_settings_tag:
        ret = handle_get_global_settings(resp);
        break;
    case cormoran_runtime_combo_Request_set_timeout_ms_tag:
        ret = handle_set_timeout_ms(&req.request_type.set_timeout_ms, resp);
        break;
    case cormoran_runtime_combo_Request_set_slow_release_tag:
        ret = handle_set_slow_release(&req.request_type.set_slow_release, resp);
        break;
    case cormoran_runtime_combo_Request_save_tag:
        ret = handle_save(resp);
        break;
    case cormoran_runtime_combo_Request_discard_tag:
        ret = handle_discard(resp);
        break;
    case cormoran_runtime_combo_Request_set_require_prior_idle_ms_tag:
        ret = handle_set_require_prior_idle_ms(&req.request_type.set_require_prior_idle_ms, resp);
        break;
    case cormoran_runtime_combo_Request_reset_combo_tag:
        ret = handle_reset_combo(&req.request_type.reset_combo, resp);
        break;
    case cormoran_runtime_combo_Request_apply_combo_tag:
        /* The response has the result. Do not also notify about each record. */
        zmk_custom_settings_notify_suppress_begin();
        handle_apply_combo(&req.request_type.apply_combo, resp);
        zmk_custom_settings_notify_suppress_end();
        break;
    case cormoran_runtime_combo_Request_apply_global_settings_tag:
        zmk_custom_settings_notify_suppress_begin();
        handle_apply_global_settings(&req.request_type.apply_global_settings, resp);
        zmk_custom_settings_notify_suppress_end();
        break;
    default:
        ret = -ENOTSUP;
        break;
    }

    if (ret < 0) {
        set_errno_error(resp, "Runtime combo request", ret);
    }
    return true;
}

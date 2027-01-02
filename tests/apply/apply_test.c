/*
 * Copyright (c) 2026 ihiroky
 *
 * SPDX-License-Identifier: MIT
 *
 * Drives the Apply requests through the registered Studio subsystem, on a
 * settings store whose writes can fail.
 */

#include <errno.h>
#include <string.h>

#include <pb_decode.h>
#include <pb_encode.h>
#include <dt-bindings/zmk/keys.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/studio/core.h>
#include <zmk/studio/custom.h>

#include <cormoran/runtime_combo/runtime_combo.h>
#include <cormoran/runtime_combo/runtime_combo.pb.h>
#include <cormoran/zmk/custom_settings.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

typedef cormoran_runtime_combo_Request Request;
typedef cormoran_runtime_combo_Response Response;
typedef cormoran_runtime_combo_Combo Combo;

#define TAG(name) cormoran_runtime_combo_Request_##name##_tag
#define CODE(name) cormoran_runtime_combo_ErrorCode_ERROR_CODE_##name
#define SOURCE(name) cormoran_runtime_combo_ComboSource_COMBO_SOURCE_##name
#define STORAGE_PREFIX "custom_settings/" ZMK_RUNTIME_COMBO_SUBSYSTEM_ID "/"

static int failures;

#define EXPECT(cond)                                                                               \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            failures++;                                                                            \
            LOG_ERR("FAIL: line %d: %s", __LINE__, #cond);                                         \
        }                                                                                          \
    } while (0)

static void report(const char *name) {
    if (failures == 0) {
        LOG_INF("PASS: %s", name);
    }
    failures = 0;
}

/* Settings store */

static struct record {
    char name[SETTINGS_MAX_NAME_LEN];
    uint8_t data[80];
    size_t len;
} records[96];
static int writes;
/* Writes with these numbers fail, counted from the last arm_failure(). */
static int fail_from = INT_MAX;
static int fail_to = INT_MAX;

static void arm_failure(int from, int to) {
    writes = 0;
    fail_from = from;
    fail_to = to;
}

static struct record *find_record(const char *name) {
    for (size_t i = 0; i < ARRAY_SIZE(records); i++) {
        if (strcmp(records[i].name, name) == 0) {
            return &records[i];
        }
    }
    return NULL;
}

static ssize_t read_record(void *arg, void *data, size_t len) {
    const struct record *record = arg;
    size_t size = MIN(len, record->len);
    memcpy(data, record->data, size);
    return size;
}

static int store_load(struct settings_store *cs, const struct settings_load_arg *arg) {
    for (size_t i = 0; i < ARRAY_SIZE(records); i++) {
        if (records[i].name[0]) {
            settings_call_set_handler(records[i].name, records[i].len, read_record, &records[i],
                                      arg);
        }
    }
    return 0;
}

static int store_save(struct settings_store *cs, const char *name, const char *value, size_t len) {
    int number = writes++;
    if (number >= fail_from && number < fail_to) {
        return -EIO;
    }
    struct record *record = find_record(name);
    /* Like NVS, storing an empty value deletes the record. */
    if (!value || len == 0) {
        if (record) {
            *record = (struct record){0};
        }
        return 0;
    }
    if (!record) {
        record = find_record("");
    }
    if (!record || len > sizeof(record->data)) {
        return -ENOMEM;
    }
    strcpy(record->name, name);
    memcpy(record->data, value, len);
    record->len = len;
    return 0;
}

static int store_init(void) {
    static const struct settings_store_itf itf = {.csi_load = store_load, .csi_save = store_save};
    static struct settings_store store = {.cs_itf = &itf};
    int ret = settings_subsys_init();
    if (ret == 0) {
        settings_src_register(&store);
        settings_dst_register(&store);
    }
    return ret;
}

SYS_INIT(store_init, APPLICATION, 0);

/* Go back to what a restart would load. */
static void reload(void) {
    static const char *const arrays[] = {ZMK_RUNTIME_COMBO_COMBOS_KEY, ZMK_RUNTIME_COMBO_NAMES_KEY,
                                         ZMK_RUNTIME_COMBO_BEHAVIORS_KEY};
    for (size_t i = 0; i < ARRAY_SIZE(arrays); i++) {
        zmk_custom_setting_discard(
            zmk_custom_setting_find_array(ZMK_RUNTIME_COMBO_SUBSYSTEM_ID, arrays[i]));
    }
    zmk_custom_settings_discard_scope(ZMK_RUNTIME_COMBO_SUBSYSTEM_ID, NULL, NULL, NULL);
    zmk_runtime_combo_invalidate_cache();
}

/* Requests */

static bool read_payload(pb_istream_t *stream, const pb_field_t *field, void **arg) {
    static uint8_t bytes[256];
    size_t size = stream->bytes_left;
    if (size > sizeof(bytes) || !pb_read(stream, bytes, size)) {
        return false;
    }
    *(pb_istream_t *)*arg = pb_istream_from_buffer(bytes, size);
    return true;
}

static size_t request_size;

/* Encode the request, run the handler, and decode the response as Studio would. */
static Response call(const Request *request) {
    Response response = cormoran_runtime_combo_Response_init_zero;
    zmk_custom_CallRequest raw = zmk_custom_CallRequest_init_zero;
    pb_ostream_t out = pb_ostream_from_buffer(raw.payload.bytes, sizeof(raw.payload.bytes));
    if (!pb_encode(&out, cormoran_runtime_combo_Request_fields, request)) {
        LOG_ERR("FAIL: cannot encode the request");
        return response;
    }
    request_size = raw.payload.size = out.bytes_written;

    zmk_custom_CallResponse wrapped = zmk_custom_CallResponse_init_zero;
    STRUCT_SECTION_FOREACH(zmk_rpc_custom_subsystem, subsystem) {
        if (strcmp(subsystem->identifier, ZMK_RUNTIME_COMBO_SUBSYSTEM_ID) == 0) {
            subsystem->handler(&raw, &wrapped.payload);
        }
    }
    static uint8_t encoded[300];
    out = pb_ostream_from_buffer(encoded, sizeof(encoded));
    bool ok = pb_encode(&out, zmk_custom_CallResponse_fields, &wrapped);
    pb_istream_t payload;
    zmk_custom_CallResponse unwrapped = zmk_custom_CallResponse_init_zero;
    unwrapped.payload.funcs.decode = read_payload;
    unwrapped.payload.arg = &payload;
    pb_istream_t in = pb_istream_from_buffer(encoded, out.bytes_written);
    if (!ok || !pb_decode(&in, zmk_custom_CallResponse_fields, &unwrapped) ||
        !pb_decode(&payload, cormoran_runtime_combo_Response_fields, &response)) {
        LOG_ERR("FAIL: cannot decode the response");
    }
    return response;
}

/* The error code, or -1 for a successful response. */
static int error_of(const Request *request) {
    const Response response = call(request);
    return response.which_response_type == cormoran_runtime_combo_Response_error_tag
               ? (int)response.response_type.error.code
               : -1;
}

static Combo get(uint32_t index) {
    const Response response = call(
        &(Request){.which_request_type = TAG(get_combo), .request_type.get_combo.index = index});
    if (response.which_response_type != cormoran_runtime_combo_Response_get_combo_tag) {
        LOG_ERR("FAIL: GetCombo %u returned an error", index);
    }
    return response.response_type.get_combo.combo;
}

static cormoran_runtime_combo_GlobalSettings get_globals(void) {
    return call(&(Request){.which_request_type = TAG(get_global_settings)})
        .response_type.get_global_settings.settings;
}

static uint32_t key_press;

static Request apply_request(uint32_t index) {
    return (Request){.which_request_type = TAG(apply_combo),
                     .request_type.apply_combo.index = index};
}

/* A combo of two neighboring keys that presses `key`. */
static Request new_combo(uint32_t index, uint16_t position, uint32_t key, const char *name) {
    Request request = apply_request(index);
    cormoran_runtime_combo_ApplyComboRequest *apply = &request.request_type.apply_combo;
    apply->key_positions_count = 2;
    apply->key_positions[0] = position;
    apply->key_positions[1] = position + 1;
    apply->has_behavior = true;
    apply->behavior.behavior_id = key_press;
    apply->behavior.param1 = key;
    apply->has_name = true;
    strcpy(apply->name, name);
    return request;
}

static Request reset_request(uint32_t index) {
    Request request = apply_request(index);
    request.request_type.apply_combo.reset = true;
    return request;
}

static void stage(uint32_t index) {
    const struct zmk_runtime_combo_config combo = {
        .enabled = true,
        .key_position_len = 2,
        .key_positions = {8, 9},
        .behavior = {.behavior_dev = "key_press", .param1 = Z},
    };
    EXPECT(zmk_runtime_combo_write(index, &combo, false) == 0);
}

/* Tests */

static void test_locked(void) {
    zmk_studio_core_lock();
    static const pb_size_t changes[] = {
        TAG(set_combo),
        TAG(set_combo_name),
        TAG(delete_combo),
        TAG(set_timeout_ms),
        TAG(set_slow_release),
        TAG(save),
        TAG(discard),
        TAG(set_require_prior_idle_ms),
        TAG(reset_combo),
        TAG(apply_combo),
        TAG(apply_global_settings),
    };
    for (size_t i = 0; i < ARRAY_SIZE(changes); i++) {
        EXPECT(error_of(&(Request){.which_request_type = changes[i]}) == CODE(LOCKED));
    }
    EXPECT(get_globals().api_version == 1);
    EXPECT(get(0).source == SOURCE(EMPTY));
    EXPECT(error_of(&(Request){.which_request_type = TAG(list_combos)}) == -1);
    zmk_studio_core_unlock();
    report("locked");
}

/* Nothing of an earlier combo may be left to build a new one from. */
static void expect_unused(uint32_t index) {
    const Combo combo = get(index);
    EXPECT(combo.source == SOURCE(EMPTY) && combo.key_positions_count == 0);
    EXPECT(combo.behavior.behavior_id == 0 && combo.behavior.param1 == 0);
    EXPECT(!combo.enabled && combo.name[0] == '\0');
    Request request = new_combo(index, 0, B, "");
    request.request_type.apply_combo.has_behavior = false;
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
}

static void test_apply(void) {
    const Combo empty = get(1);
    EXPECT(empty.index == 1 && empty.key_positions_count == 0 && !empty.unsaved);

    Request request = new_combo(1, 0, B, "Left");
    request.request_type.apply_combo.has_expected_revision = true;
    request.request_type.apply_combo.expected_revision = empty.revision;
    EXPECT(error_of(&request) == -1);
    reload();
    Combo combo = get(1);
    EXPECT(combo.enabled && combo.source == SOURCE(RUNTIME) && combo.key_positions_count == 2);
    EXPECT(combo.behavior.behavior_id == key_press && combo.behavior.param1 == B);
    EXPECT(strcmp(combo.name, "Left") == 0 && combo.revision != empty.revision);
    EXPECT(get(0).source == SOURCE(EMPTY));

    /* The revision is out of date now. */
    EXPECT(error_of(&request) == CODE(CONFLICT));
    request.request_type.apply_combo.has_expected_revision = false;
    arm_failure(INT_MAX, INT_MAX);
    EXPECT(error_of(&request) == -1 && writes == 0);

    /* Unset fields stay. */
    request = apply_request(1);
    request.request_type.apply_combo.has_enabled = true;
    request.request_type.apply_combo.has_timeout_ms = true;
    request.request_type.apply_combo.timeout_ms = 80;
    EXPECT(error_of(&request) == -1 && writes == 1);
    reload();
    combo = get(1);
    EXPECT(!combo.enabled && combo.timeout_ms == 80 && combo.behavior.param1 == B);
    EXPECT(strcmp(combo.name, "Left") == 0);

    EXPECT(error_of(&(Request){.which_request_type = TAG(delete_combo),
                               .request_type.delete_combo = {.index = 1, .persist = true}}) == -1);
    combo = get(1);
    EXPECT(combo.source == SOURCE(EMPTY) && combo.key_positions_count == 0);
    request = reset_request(1);
    EXPECT(error_of(&request) == -1);
    reload();
    EXPECT(get(1).revision == empty.revision);
    expect_unused(1);
    report("apply");
}

static void test_invalid(void) {
    Request request = new_combo(CONFIG_ZMK_RUNTIME_COMBO_MAX_COMBOS, 0, B, "");
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    request = new_combo(0, 0, B, "");
    request.request_type.apply_combo.key_positions[1] = 0;
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    request.request_type.apply_combo.key_positions[1] = 10;
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    request = new_combo(0, 0, B, "");
    request.request_type.apply_combo.key_positions_count = 1;
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    request = new_combo(0, 0, B, "");
    request.request_type.apply_combo.behavior.behavior_id = 0xfff0;
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    request = new_combo(0, 0, B, "");
    request.request_type.apply_combo.has_slow_release_override = true;
    request.request_type.apply_combo.slow_release_override = 3;
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    request = new_combo(0, 0, B, "");
    request.request_type.apply_combo.reset = true;
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    /* A name does not make a combo. */
    request = apply_request(0);
    request.request_type.apply_combo.has_name = true;
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    EXPECT(get(0).source == SOURCE(EMPTY));
    report("invalid");
}

static void test_unsaved(void) {
    Request request = new_combo(0, 0, B, "Zero");
    EXPECT(error_of(&request) == -1);
    request = new_combo(2, 2, C, "Two");
    EXPECT(error_of(&request) == -1);

    stage(2);
    EXPECT(get(2).unsaved && !get(0).unsaved);
    EXPECT(error_of(&request) == CODE(UNSAVED_CHANGES));
    /* Changing another combo neither stores nor drops the change. */
    request = new_combo(0, 4, D, "Zero");
    EXPECT(error_of(&request) == -1);
    EXPECT(get(2).unsaved && get(2).behavior.param1 == Z);
    EXPECT(error_of(&(Request){.which_request_type = TAG(discard)}) == -1);
    EXPECT(!get(2).unsaved && get(2).behavior.param1 == C);
    EXPECT(get(0).behavior.param1 == D);

    /* A change to an unused slot goes away as well. */
    stage(1);
    EXPECT(error_of(&(Request){.which_request_type = TAG(discard)}) == -1);
    EXPECT(get(1).source == SOURCE(EMPTY) && !get(1).unsaved);
    report("unsaved");
}

/* Fail each write of the request in turn. The slot has to keep its content. */
static void expect_rollback(const Request *request, int request_writes) {
    const uint32_t index = request->request_type.apply_combo.index;
    const Combo before = get(index);
    for (int i = 0; i < request_writes; i++) {
        arm_failure(i, i + 1);
        EXPECT(error_of(request) == CODE(STORAGE_FAILED));
        EXPECT(writes > i);
        arm_failure(INT_MAX, INT_MAX);
        for (int pass = 0; pass < 2; pass++) {
            const Combo after = get(index);
            EXPECT(after.revision == before.revision && !after.unsaved);
            EXPECT(after.source == before.source);
            EXPECT(after.key_positions_count == before.key_positions_count);
            reload();
        }
    }
    arm_failure(INT_MAX, INT_MAX);
}

static void test_storage_failure(void) {
    /* Changes all three records of slot 2. */
    Request request = new_combo(2, 6, E, "Changed");
    expect_rollback(&request, 3);
    /* Also grows the three arrays, which stay grown after the first attempt. */
    request = new_combo(4, 6, E, "New");
    expect_rollback(&request, 3);
    expect_unused(4);
    request = reset_request(2);
    expect_rollback(&request, 2);

    /* The behavior is stored, then nothing can be written anymore. */
    request = new_combo(2, 6, E, "Changed");
    arm_failure(1, INT_MAX);
    EXPECT(error_of(&request) == CODE(STATE_UNKNOWN));
    arm_failure(INT_MAX, INT_MAX);
    request = new_combo(2, 2, C, "Two");
    EXPECT(error_of(&request) == -1);
    report("storage failure");
}

static void test_missing_behavior(void) {
    struct record *record = find_record(STORAGE_PREFIX ZMK_RUNTIME_COMBO_BEHAVIORS_KEY "/2");
    EXPECT(record);
    if (!record) {
        return;
    }
    const uint32_t revision = get(2).revision;
    /* Stored by a firmware that has more behaviors. */
    sys_put_le16(0x7ff0, &record->data[0]);
    reload();
    Combo combo = get(2);
    EXPECT(combo.source == SOURCE(RUNTIME) && combo.key_positions_count == 2);
    EXPECT(combo.behavior.behavior_id == 0 && combo.revision != revision);

    Request request = apply_request(2);
    request.request_type.apply_combo.has_enabled = true;
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    request = new_combo(2, 2, C, "Two");
    EXPECT(error_of(&request) == -1 && get(2).revision == revision);

    /* A body of an unknown format can only be replaced or removed. */
    record = find_record(STORAGE_PREFIX ZMK_RUNTIME_COMBO_COMBOS_KEY "/2");
    EXPECT(record);
    if (record) {
        record->data[0] = 0xff;
    }
    reload();
    combo = get(2);
    EXPECT(combo.source == SOURCE(RUNTIME) && combo.key_positions_count == 0);
    request = reset_request(2);
    EXPECT(error_of(&request) == -1 && get(2).source == SOURCE(EMPTY));
    report("missing behavior");
}

static void test_largest_request(void) {
    Request request = new_combo(CONFIG_ZMK_RUNTIME_COMBO_MAX_COMBOS - 1, 0, B, "");
    cormoran_runtime_combo_ApplyComboRequest *apply = &request.request_type.apply_combo;
    apply->key_positions_count = 10;
    for (size_t i = 0; i < apply->key_positions_count; i++) {
        apply->key_positions[i] = i;
    }
    apply->has_layer_mask = apply->has_timeout_ms = apply->has_require_prior_idle_ms = true;
    apply->layer_mask = UINT32_MAX;
    apply->timeout_ms = apply->require_prior_idle_ms = UINT16_MAX;
    memset(apply->name, 'n', 63);
    EXPECT(error_of(&request) == -1 && request_size > 100);
    reload();
    const Combo combo = get(apply->index);
    EXPECT(combo.key_positions_count == 10 && combo.layer_mask == UINT32_MAX);
    EXPECT(strlen(combo.name) == 63 && combo.timeout_ms == UINT16_MAX);
    request = reset_request(apply->index);
    EXPECT(error_of(&request) == -1);
    report("large request");
}

static void test_globals(void) {
    const cormoran_runtime_combo_GlobalSettings before = get_globals();
    Request request = {
        .which_request_type = TAG(apply_global_settings),
        .request_type.apply_global_settings =
            {
                .has_expected_revision = true,
                .expected_revision = before.revision,
                .has_timeout_ms = true,
                .timeout_ms = 70,
                .has_slow_release = true,
                .slow_release = true,
                .has_require_prior_idle_ms = true,
                .require_prior_idle_ms = 90,
            },
    };
    for (int i = 0; i < 3; i++) {
        arm_failure(i, i + 1);
        EXPECT(error_of(&request) == CODE(STORAGE_FAILED));
        arm_failure(INT_MAX, INT_MAX);
        EXPECT(get_globals().revision == before.revision && !get_globals().unsaved);
    }
    EXPECT(zmk_runtime_combo_write_timeout_ms(60, false) == 0);
    EXPECT(get_globals().unsaved && !get(0).unsaved);
    EXPECT(error_of(&request) == CODE(UNSAVED_CHANGES));
    reload();

    EXPECT(error_of(&request) == -1);
    EXPECT(error_of(&request) == CODE(CONFLICT));
    reload();
    cormoran_runtime_combo_GlobalSettings after = get_globals();
    EXPECT(after.timeout_ms == 70 && after.slow_release && after.require_prior_idle_ms == 90);

    request.request_type.apply_global_settings =
        (cormoran_runtime_combo_ApplyGlobalSettingsRequest){.has_timeout_ms = true};
    EXPECT(error_of(&request) == CODE(INVALID_ARGUMENT));
    request.request_type.apply_global_settings =
        (cormoran_runtime_combo_ApplyGlobalSettingsRequest){.has_slow_release = true,
                                                            .has_require_prior_idle_ms = true};
    EXPECT(error_of(&request) == -1);
    EXPECT(get_globals().timeout_ms == 70 && !get_globals().slow_release);
    report("global settings");
}

/* Keys */

static uint32_t held;
static int held_count;

static int on_keycode(const zmk_event_t *event) {
    const struct zmk_keycode_state_changed *key = as_zmk_keycode_state_changed(event);
    if (key) {
        held_count += key->state ? 1 : -1;
        held = key->state ? key->keycode : 0;
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(apply_test, on_keycode);
ZMK_SUBSCRIPTION(apply_test, zmk_keycode_state_changed);

static void press(uint32_t position, bool pressed) {
    raise_zmk_position_state_changed((struct zmk_position_state_changed){
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
        .position = position,
        .state = pressed,
        .timestamp = k_uptime_get(),
    });
}

/* Hold a combo while `change` is stored. Releasing it has to end what it pressed. */
static void expect_release_after(const Request *change) {
    Request request = new_combo(0, 4, D, "Held");
    EXPECT(error_of(&request) == -1);
    press(4, true);
    press(5, true);
    EXPECT(held_count == 1 && held == (D & 0xffff));
    EXPECT(error_of(change) == -1);
    press(4, false);
    press(5, false);
    EXPECT(held_count == 0);
}

static void test_change_while_held(void) {
    Request change = new_combo(0, 4, E, "Held");
    expect_release_after(&change);
    press(4, true);
    press(5, true);
    EXPECT(held_count == 1 && held == (E & 0xffff));
    press(5, false);
    press(4, false);
    EXPECT(held_count == 0);

    change = reset_request(0);
    expect_release_after(&change);
    change = (Request){.which_request_type = TAG(delete_combo),
                       .request_type.delete_combo = {.index = 0, .persist = true}};
    expect_release_after(&change);
    change = new_combo(0, 6, E, "Held");
    change.request_type.apply_combo.key_positions_count = 3;
    change.request_type.apply_combo.key_positions[2] = 8;
    expect_release_after(&change);
    report("change while held");
}

/* A combo stored before this boot, and a key event before the settings are loaded. ZMK's mock
 * kscan, which dongles use, sends one. */
static int store_boot_combo(void) {
    static const char id[] = "key_press";
    const uint32_t size = 1;
    /* Enabled, on positions 2 and 3 in all layers. */
    const char body[16] = {4, 1, 2, [12] = 2, [14] = 3};
    char behavior[6];
    sys_put_le16(1, (uint8_t *)behavior);
    sys_put_le32(E, (uint8_t *)behavior + 2);
    store_save(NULL, "behavior/local_id/1", id, sizeof(id) - 1);
    store_save(NULL, STORAGE_PREFIX "combos/_size", (const char *)&size, sizeof(size));
    store_save(NULL, STORAGE_PREFIX "combos/0", body, sizeof(body));
    store_save(NULL, STORAGE_PREFIX "behaviors/_size", (const char *)&size, sizeof(size));
    store_save(NULL, STORAGE_PREFIX "behaviors/0", behavior, sizeof(behavior));
    press(0, false);
    return 0;
}

SYS_INIT(store_boot_combo, APPLICATION, 99);

static void test_boot(void) {
    held_count = 0;
    press(2, true);
    press(3, true);
    EXPECT(held_count == 1 && held == (E & 0xffff));
    press(2, false);
    press(3, false);
    EXPECT(held_count == 0);
    for (size_t i = 0; i < ARRAY_SIZE(records); i++) {
        if (strncmp(records[i].name, STORAGE_PREFIX, strlen(STORAGE_PREFIX)) == 0) {
            records[i] = (struct record){0};
        }
    }
    reload();
    report("stored combo after an early key event");
}

static void run(struct k_work *work) {
    key_press = zmk_behavior_get_local_id("key_press");
    test_boot();
    test_locked();
    test_apply();
    test_invalid();
    test_unsaved();
    test_storage_failure();
    test_missing_behavior();
    test_largest_request();
    test_globals();
    test_change_while_held();
}

static K_WORK_DEFINE(run_work, run);

/* Behavior IDs become available after the settings are loaded. */
static int on_initialized(const zmk_event_t *event) {
    k_work_submit(&run_work);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(apply_test_start, on_initialized);
ZMK_SUBSCRIPTION(apply_test_start, zmk_custom_settings_initialized);

#include "tsc_internal.h"

static tsc_jsonbuf_t g_test262_stdout;
static bool g_test262_started = false;
static tsc_test262_eval_script_callback_t g_test262_eval_script_callback = NULL;
static tsc_test262_direct_eval_callback_t g_test262_direct_eval_callback = NULL;
static tsc_test262_indirect_eval_callback_t g_test262_indirect_eval_callback = NULL;
static const char test262_host_realm_state_key;

void tsc_test262_install_current_realm_globals(void);

tsc_value_t tsc_eval_indirect(tsc_array_t* args) {
    tsc_value_t source = args && args->len > 0
        ? TSC_ARR(tsc_value_t, args, 0)
        : tsc_value_undefined();
    if (!value_is_box(source) || value_tag(source) != TSC_VALUE_TAG_STRING) return source;
    if (!g_test262_indirect_eval_callback) {
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("indirect eval has no finite AOT source graph"));
    }
    tsc_parse_unit_t* volatile unit = tsc_parse_unit_new();
    tsc_parse_unit_t* previous = tsc_parse_unit_swap(unit);
    tsc_environment_t* previous_environment = tsc_environment_current();
    (void)tsc_environment_swap(NULL);
    tsc_value_t result = g_test262_indirect_eval_callback(tsc_value_as_string(source));
    (void)tsc_parse_unit_swap(previous);
    (void)tsc_environment_swap(previous_environment);
    (void)unit;
    return result;
}

void tsc_test262_set_eval_script_callback(tsc_test262_eval_script_callback_t callback) {
    g_test262_eval_script_callback = callback;
}

void tsc_test262_set_direct_eval_callback(tsc_test262_direct_eval_callback_t callback) {
    g_test262_direct_eval_callback = callback;
}

void tsc_test262_set_indirect_eval_callback(tsc_test262_indirect_eval_callback_t callback) {
    g_test262_indirect_eval_callback = callback;
}

tsc_value_t tsc_test262_direct_eval(tsc_value_t source, bool strict_caller, unsigned context) {
    if (!value_is_box(source) || value_tag(source) != TSC_VALUE_TAG_STRING) return source;
    if (!g_test262_direct_eval_callback) {
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("direct eval has no finite AOT source graph"));
    }
    tsc_parse_unit_t* volatile unit = tsc_parse_unit_new();
    tsc_parse_unit_t* previous = tsc_parse_unit_swap(unit);
    tsc_environment_t* previous_environment = tsc_environment_current();
    tsc_value_t result = g_test262_direct_eval_callback(tsc_value_as_string(source), strict_caller, context);
    (void)tsc_parse_unit_swap(previous);
    (void)tsc_environment_swap(previous_environment);
    (void)unit;
    return result;
}

tsc_value_t tsc_test262_direct_eval_call(
    tsc_value_t callee,
    tsc_value_t receiver,
    tsc_value_t args,
    bool strict_caller,
    unsigned context,
    bool tail_position
) {
    if (tsc_value_eq(callee, tsc_eval_intrinsic_value())) {
            tsc_array_t* list = tsc_value_as_array(args);
            tsc_value_t source = list && list->len > 0
                ? TSC_ARR(tsc_value_t, list, 0)
                : tsc_value_undefined();
        return tsc_test262_direct_eval(source, strict_caller, context);
    }
    /* Any other callee is an ordinary EvaluateCall, which keeps the call's
     * tail position (ECMA-262 13.3.6.1 step 7). */
    return tail_position
        ? tsc_value_tail_call(callee, receiver, args)
        : tsc_value_apply_function(callee, receiver, args);
}

static void test262_capture_print_args(tsc_array_t* args) {
    if (!g_test262_started) {
        tsc_jsonbuf_init(&g_test262_stdout);
        g_test262_started = true;
    }
    tsc_value_t value = args && args->len > 0
        ? TSC_ARR(tsc_value_t, args, 0)
        : tsc_value_undefined();
    tsc_str_t* text = tsc_value_to_string(value);
    if (text) tsc_jsonbuf_append(&g_test262_stdout, text->data, text->len);
    tsc_jsonbuf_byte(&g_test262_stdout, '\n');
}

bool tsc_test262_capture_console(tsc_str_t* text) {
    if(!g_test262_started)return false;
    if(text)tsc_jsonbuf_append(&g_test262_stdout,text->data,text->len);
    tsc_jsonbuf_byte(&g_test262_stdout,'\n');
    return true;
}

static tsc_value_t test262_host_print(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    (void)this_arg;
    test262_capture_print_args(args);
    return tsc_value_undefined();
}

static tsc_value_t test262_host_gc(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    (void)this_arg;
    (void)args;
#ifdef TSC_NO_GC
    tsc_throw_error(TSC_ERROR_ERROR, tsc_str_from_cstr("garbage collection is unavailable in this runtime build"));
#else
    GC_gcollect();
#endif
    return tsc_value_undefined();
}

static tsc_value_t test262_host_detach_array_buffer(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    (void)this_arg;
    tsc_value_t value = args && args->len > 0
        ? TSC_ARR(tsc_value_t, args, 0)
        : tsc_value_undefined();
    /* DetachArrayBuffer (ES2026 25.1.3.5) applies to an ArrayBuffer; any other
     * argument is a TypeError, as tsc_array_buffer_detach throws for a shared
     * one. It never runs program code. */
    if (!value_is_object_value(value) || !((tsc_object_t*)value_ptr(value))->is_array_buffer) {
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("detachArrayBuffer argument is not an ArrayBuffer"));
    }
    tsc_array_buffer_detach(tsc_value_as_array_buffer(value));
    return tsc_value_undefined();
}

static tsc_value_t test262_host_eval_script(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    if (!g_test262_eval_script_callback) {
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("evalScript has no finite AOT source graph"));
    }
    tsc_realm_t* realm = env ? (tsc_realm_t*)env : tsc_realm_current();
    tsc_realm_t* previous = tsc_realm_swap(realm);
    tsc_value_t source = args && args->len > 0
        ? TSC_ARR(tsc_value_t, args, 0)
        : tsc_value_undefined();
    tsc_str_t* text = tsc_value_to_string(source);
    tsc_parse_unit_t* volatile unit = tsc_parse_unit_new();
    tsc_parse_unit_t* previous_unit = tsc_parse_unit_swap(unit);
    tsc_environment_t* previous_environment = tsc_environment_swap(NULL);
    tsc_value_t result = g_test262_eval_script_callback(text);
    (void)tsc_parse_unit_swap(previous_unit);
    (void)tsc_environment_swap(previous_environment);
    (void)unit;
    (void)tsc_realm_swap(previous);
    return result;
}

static tsc_value_t test262_host_create_realm(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    (void)this_arg;
    (void)args;
    tsc_realm_t* realm = tsc_realm_new();
    tsc_realm_t* previous = tsc_realm_swap(realm);
    tsc_value_t host = tsc_test262_host_object();
    tsc_test262_install_current_realm_globals();
    (void)tsc_realm_swap(previous);
    return host;
}

static tsc_value_t test262_host_html_dda(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    (void)this_arg;
    (void)args;
    return tsc_value_null();
}

static tsc_value_t test262_abstract_module_source_body(
    void* env,
    tsc_value_t this_arg,
    tsc_array_t* args
) {
    (void)env;
    (void)this_arg;
    (void)args;
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("AbstractModuleSource is an abstract constructor"));
    return tsc_value_undefined();
}

static tsc_value_t test262_abstract_module_source_tag(void* env, tsc_value_t receiver) {
    (void)env;
    (void)receiver;
    return tsc_value_undefined();
}

static tsc_value_t test262_abstract_module_source_constructor(void) {
    tsc_realm_t* realm = tsc_realm_current();
    tsc_value_t constructor = tsc_value_function_generic_named(
        test262_abstract_module_source_body,
        realm,
        0.0,
        tsc_str_from_lit("AbstractModuleSource", 20)
    );
    tsc_value_t prototype = tsc_value_get_prop(
        constructor,
        tsc_str_from_lit("prototype", 9)
    );
    (void)tsc_value_define_property_desc(
        constructor,
        tsc_str_from_lit("prototype", 9),
        prototype,
        true,
        false,
        true,
        false,
        true,
        false,
        true
    );
    (void)tsc_value_define_property_desc(
        prototype,
        tsc_str_from_lit("constructor", 11),
        constructor,
        true,
        true,
        true,
        false,
        true,
        true,
        true
    );
    tsc_str_t* tag_key = tsc_symbol_property_key(tsc_symbol_to_string_tag());
    (void)tsc_object_define_accessor(
        (tsc_object_t*)value_ptr(prototype),
        tag_key,
        test262_abstract_module_source_tag,
        NULL,
        true,
        NULL,
        NULL,
        true,
        false,
        true,
        true,
        true
    );
    tsc_value_t tag_descriptor = tsc_value_get_own_property_descriptor(prototype, tag_key);
    tsc_value_t tag_getter = tsc_value_get_prop(
        tag_descriptor,
        tsc_str_from_lit("get", 3)
    );
    (void)tsc_value_define_property_desc(
        tag_getter,
        tsc_str_from_lit("name", 4),
        tsc_value_string(tsc_str_from_lit("get [Symbol.toStringTag]", 24)),
        true,
        false,
        true,
        false,
        true,
        true,
        true
    );
    return constructor;
}

tsc_value_t tsc_test262_host_object(void) {
    tsc_object_t* host = (tsc_object_t*)tsc_realm_state_get(&test262_host_realm_state_key);
    if (!host) {
        tsc_realm_t* realm = tsc_realm_current();
        tsc_value_t global = tsc_global_object();
        tsc_runtime_lock();
        host = (tsc_object_t*)tsc_realm_state_get(&test262_host_realm_state_key);
        if (!host) {
            tsc_object_t* object = tsc_object_new();
            (void)tsc_object_define_desc(
                object,
                tsc_str_from_lit("global", 6),
                global,
                true,
                true,
                true,
                false,
                true,
                true,
                true
            );
            (void)tsc_object_define_desc(object,tsc_str_from_cstr("agent"),tsc_test262_agent_object(),true,true,true,true,true,true,true);
            (void)tsc_object_define_desc(
                object,
                tsc_str_from_lit("gc", 2),
                tsc_value_function_builtin_named(
                    test262_host_gc,
                    realm,
                    0.0,
                    tsc_str_from_lit("gc", 2)
                ),
                true,
                true,
                true,
                false,
                true,
                true,
                true
            );
            (void)tsc_object_define_desc(
                object,
                tsc_str_from_lit("evalScript", 10),
                tsc_value_function_builtin_named(
                    test262_host_eval_script,
                    realm,
                    1.0,
                    tsc_str_from_lit("evalScript", 10)
                ),
                true,
                true,
                true,
                false,
                true,
                true,
                true
            );
            (void)tsc_object_define_desc(
                object,
                tsc_str_from_lit("createRealm", 11),
                tsc_value_function_builtin_named(
                    test262_host_create_realm,
                    realm,
                    0.0,
                    tsc_str_from_lit("createRealm", 11)
                ),
                true,
                true,
                true,
                false,
                true,
                true,
                true
            );
            (void)tsc_object_define_desc(
                object,
                tsc_str_from_lit("detachArrayBuffer", 17),
                tsc_value_function_builtin_named(
                    test262_host_detach_array_buffer,
                    realm,
                    1.0,
                    tsc_str_from_lit("detachArrayBuffer", 17)
                ),
                true,
                true,
                true,
                false,
                true,
                true,
                true
            );
            tsc_value_t html_dda = tsc_value_function_builtin_named(
                test262_host_html_dda,
                realm,
                0.0,
                tsc_str_from_lit("IsHTMLDDA", 9)
            );
            tsc_value_mark_html_dda(html_dda);
            (void)tsc_object_define_desc(
                object,
                tsc_str_from_lit("IsHTMLDDA", 9),
                html_dda,
                true,
                true,
                true,
                false,
                true,
                true,
                true
            );
            (void)tsc_object_define_desc(
                object,
                tsc_str_from_lit("AbstractModuleSource", 20),
                test262_abstract_module_source_constructor(),
                true,
                true,
                true,
                false,
                true,
                true,
                true
            );
            host = object;
            tsc_realm_state_set(&test262_host_realm_state_key, host);
        }
        tsc_runtime_unlock();
    }
    return tsc_value_object(host);
}

static void append_literal(tsc_jsonbuf_t* out, const char* value) {
    tsc_jsonbuf_append(out, value, strlen(value));
}

static void append_json_cstr(tsc_jsonbuf_t* out, const char* value) {
    tsc_jsonbuf_str(out, tsc_str_from_cstr(value ? value : ""));
}

static bool string_equals_literal(const tsc_str_t* value, const char* literal) {
    size_t length = strlen(literal);
    return value && value->len == length && memcmp(value->data, literal, length) == 0;
}

static tsc_str_t* error_constructor_name(tsc_value_t error) {
    if (tsc_util_types_is_native_error(error)) {
        tsc_error_t* native_error = tsc_value_as_error(error);
        return native_error ? native_error->name : NULL;
    }
    if (!tsc_value_is_object(error)) return NULL;

    TSC_TRY_FRAME(frame);
    tsc_try_push(&frame);
    if (setjmp(frame.jb) != 0) {
        tsc_try_pop();
        return NULL;
    }
    tsc_value_t constructor = tsc_value_get_prop(error, tsc_str_from_lit("constructor", 11));
    tsc_value_t name = tsc_value_get_prop(constructor, tsc_str_from_lit("name", 4));
    tsc_str_t* type = tsc_value_typeof(name);
    tsc_str_t* result = string_equals_literal(type, "string") ? tsc_value_as_string(name) : NULL;
    tsc_try_pop();
    return result;
}

static void append_stdout_field(tsc_jsonbuf_t* out) {
    if (!g_test262_started || g_test262_stdout.len == 0) return;
    append_literal(out, ",\"stdout\":");
    tsc_str_t value = {
        .len = g_test262_stdout.len,
        .data = g_test262_stdout.data,
        .hash = 0,
        .symbol_key = NULL,
    };
    tsc_jsonbuf_str(out, &value);
}

static void write_json(tsc_jsonbuf_t* out) {
    tsc_str_t* json = tsc_jsonbuf_finish(out);
    if (json->len > 0) fwrite(json->data, 1, json->len, stdout);
    fputc('\n', stdout);
}

static void write_throw_with_name(
    const char* scenario_id,
    const char* origin,
    const tsc_str_t* constructor_name
) {
    tsc_jsonbuf_t out;
    tsc_jsonbuf_init(&out);
    append_literal(&out, "{\"protocolVersion\":4,\"scenarioId\":");
    append_json_cstr(&out, scenario_id);
    append_literal(&out, ",\"kind\":\"throw\",\"phase\":\"runtime\",\"origin\":");
    append_json_cstr(&out, origin);
    append_literal(&out, ",\"errorConstructor\":");
    if (constructor_name) tsc_jsonbuf_str(&out, constructor_name);
    else append_literal(&out, "null");
    append_stdout_field(&out);
    tsc_jsonbuf_byte(&out, '}');
    write_json(&out);
}

static bool line_equals(const char* line, size_t length, const char* expected) {
    size_t expected_length = strlen(expected);
    return length == expected_length && memcmp(line, expected, length) == 0;
}

typedef struct {
    size_t completions;
    size_t failures;
    const char* failure_name;
    size_t failure_name_length;
} async_markers_t;

static async_markers_t scan_async_markers(void) {
    async_markers_t markers = {0};
    if (!g_test262_started) return markers;
    const char* complete = "Test262:AsyncTestComplete";
    const char* failure = "Test262:AsyncTestFailure:";
    size_t failure_prefix_length = strlen(failure);
    size_t offset = 0;
    while (offset < g_test262_stdout.len) {
        size_t end = offset;
        while (end < g_test262_stdout.len && g_test262_stdout.data[end] != '\n') end++;
        const char* line = g_test262_stdout.data + offset;
        size_t length = end - offset;
        if (line_equals(line, length, complete)) {
            markers.completions++;
        } else if (length > failure_prefix_length && memcmp(line, failure, failure_prefix_length) == 0) {
            markers.failures++;
            const char* name = line + failure_prefix_length;
            const char* name_end = memchr(name, ':', length - failure_prefix_length);
            markers.failure_name = name;
            markers.failure_name_length = name_end ? (size_t)(name_end - name) : length - failure_prefix_length;
        }
        offset = end < g_test262_stdout.len ? end + 1 : end;
    }
    return markers;
}

void tsc_test262_install_current_realm_globals(void) {
    tsc_realm_t* realm = tsc_realm_current();
    typedef struct {
        const char* name;
        size_t length;
        tsc_value_t value;
    } test262_global_binding_t;
    const test262_global_binding_t bindings[] = {
        { "$262", 4, tsc_test262_host_object() },
        {
            "eval",
            4,
            tsc_eval_intrinsic_value()
        },
        {
            "print",
            5,
            tsc_value_function_builtin_named(
                test262_host_print,
                realm,
                1.0,
                tsc_str_from_lit("print", 5)
            )
        },
    };
    tsc_value_t global = tsc_global_object();
    for (size_t index = 0; index < sizeof(bindings) / sizeof(bindings[0]); index++) {
        if (!tsc_value_define_property_desc(
            global,
            tsc_str_from_lit(bindings[index].name, bindings[index].length),
            bindings[index].value,
            true,
            true,
            true,
            false,
            true,
            true,
            true
        )) {
            tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("cannot install Test262 host global"));
        }
    }
}

void tsc_test262_begin(bool can_block) {
    tsc_atomics_set_can_block(can_block);
    if (!g_test262_started) {
        tsc_jsonbuf_init(&g_test262_stdout);
        g_test262_started = true;
    }
    tsc_test262_install_current_realm_globals();
}

void tsc_test262_write_normal(const char* scenario_id, bool async_test) {
    async_markers_t markers = scan_async_markers();
    if (async_test && (markers.failures != 0 || markers.completions > 1)) {
        tsc_str_t duplicate = {
            .len = sizeof("Test262Error") - 1,
            .data = "Test262Error",
            .hash = 0,
            .symbol_key = NULL,
        };
        tsc_str_t failure_name = {
            .len = markers.failure_name_length,
            .data = markers.failure_name,
            .hash = 0,
            .symbol_key = NULL,
        };
        write_throw_with_name(
            scenario_id,
            "async-completion",
            markers.failures == 1 && markers.failure_name_length > 0 ? &failure_name : &duplicate
        );
        return;
    }

    tsc_jsonbuf_t out;
    tsc_jsonbuf_init(&out);
    append_literal(&out, "{\"protocolVersion\":4,\"scenarioId\":");
    append_json_cstr(&out, scenario_id);
    append_literal(&out, ",\"kind\":\"normal\"");
    if (async_test && markers.completions == 1) {
        append_literal(&out, ",\"asyncCompletion\":\"Test262:AsyncTestComplete\"");
    }
    append_stdout_field(&out);
    tsc_jsonbuf_byte(&out, '}');
    write_json(&out);
}

void tsc_test262_write_throw(const char* scenario_id, const char* origin, tsc_value_t error) {
    tsc_test262_agents_abort();
    write_throw_with_name(scenario_id, origin, error_constructor_name(error));
}

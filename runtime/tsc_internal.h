
#ifndef TSC_INTERNAL_H
#define TSC_INTERNAL_H

// --- Standard Includes ---
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "tsc_runtime.h"

tsc_reference_t tsc_global_reference_capture(tsc_str_t* key, bool strict);
tsc_value_t tsc_global_reference_get_captured(const tsc_reference_t* reference);
tsc_value_t tsc_global_reference_set_captured(const tsc_reference_t* reference, tsc_value_t value);
bool tsc_global_reference_delete_captured(const tsc_reference_t* reference);
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <libgen.h>
#include <inttypes.h>
#include <limits.h>
#include <locale.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <openssl/err.h>
#include <openssl/hmac.h>
#include <openssl/opensslv.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <gmp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#if defined(__linux__)
#include <sys/sysinfo.h>
#endif
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <time.h>
#include <unicode/unorm2.h>
#include <unicode/ucol.h>
#include <unicode/ustring.h>
#include <unistd.h>

#ifndef PATH_MAX
#  define PATH_MAX 4096
#endif

// -------------------------

#include "tsc_runtime.h"

// --- Dynamic Value Structs ---
#define TSC_VALUE_BOX_MASK UINT64_C(0x7ffc000000000000)
#define TSC_VALUE_PAYLOAD_MASK UINT64_C(0x0000ffffffffffff)
#define TSC_VALUE_EXTENDED_TAG_BIT UINT64_C(0x8000000000000000)
#define TSC_VALUE_TAG_MASK UINT64_C(0x7)

typedef enum {
    TSC_VALUE_TAG_FUNCTION = 0,
    TSC_VALUE_TAG_UNDEFINED = 1,
    TSC_VALUE_TAG_NULL = 2,
    TSC_VALUE_TAG_FALSE = 3,
    TSC_VALUE_TAG_TRUE = 4,
    TSC_VALUE_TAG_STRING = 5,
    TSC_VALUE_TAG_ARRAY = 6,
    TSC_VALUE_TAG_OBJECT = 7,
    TSC_VALUE_TAG_BIGINT = 8,
    TSC_VALUE_TAG_SYMBOL = 9,
} tsc_value_tag_t;

typedef struct tsc_realm_state_entry {
    const void* key;
    void* value;
    struct tsc_realm_state_entry* next;
} tsc_realm_state_entry_t;

struct tsc_global_lexical_binding;
struct tsc_realm {
    tsc_object_t* global_object;
    struct tsc_global_lexical_binding* global_lexical_bindings;
    tsc_realm_state_entry_t* states;
};

typedef struct tsc_agent tsc_agent_t;
tsc_agent_t* tsc_agent_current(void);
tsc_agent_t* tsc_agent_new(void);
tsc_agent_t* tsc_agent_swap(tsc_agent_t* agent);
void tsc_agent_release(tsc_agent_t* agent);
bool tsc_agent_owns_jobs(void);
uint64_t tsc_agent_next_module_async_evaluation_order(void);
void tsc_agent_hold(tsc_agent_t* agent,bool value);
tsc_array_buffer_t* tsc_shared_array_buffer_clone(tsc_array_buffer_t* source);
tsc_value_t tsc_test262_agent_object(void);
void tsc_test262_install_current_realm_globals(void);
void tsc_test262_agents_finish(void);
void tsc_test262_agents_abort(void);
void tsc_test262_set_agent_callback(tsc_test262_eval_script_callback_t callback);
tsc_environment_t** tsc_agent_environment_slot(void);
struct tsc_callee_frame;
struct tsc_callee_frame** tsc_agent_callee_slot(void);
void tsc_atomics_abandon_agent(tsc_agent_t* agent);

tsc_realm_t* tsc_realm_new(void);
void* tsc_realm_state_get(const void* key);
void tsc_realm_state_set(const void* key, void* value);
/* Initialize the random stream when the owning Math intrinsic is created. */
void tsc_math_random_initialize(void);

_Static_assert(TSC_VALUE_TAG_SYMBOL < 16, "dynamic value tags must fit the NaN-box tag field");

typedef struct tsc_object_prop {
    tsc_str_t* key;
    tsc_value_t value;
    void* value_gc_root;
    bool accessor;
    bool native_data; /* Data property backed by a native field codec. */
    tsc_accessor_getter_t getter;
    void* getter_env;
    tsc_value_t getter_value;
    void* getter_value_gc_root;
    tsc_accessor_setter_t setter;
    void* setter_env;
    tsc_value_t setter_value;
    void* setter_value_gc_root;
    bool writable;
    bool enumerable;
    bool configurable;
} tsc_object_prop_t;

typedef enum {
    TSC_FUNCTION_IDENTITY_GETTER,
    TSC_FUNCTION_IDENTITY_SETTER,
    TSC_FUNCTION_IDENTITY_EVENT_LISTENER,
    TSC_FUNCTION_IDENTITY_EVENT_RAW_LISTENER,
    TSC_FUNCTION_IDENTITY_GENERIC,
    TSC_FUNCTION_IDENTITY_CLOSURE,
    TSC_FUNCTION_IDENTITY_BUILTIN,
    TSC_FUNCTION_IDENTITY_BOUND,
} tsc_function_identity_kind_t;
typedef struct {
    tsc_function_identity_kind_t kind;
    tsc_realm_t* realm;
    tsc_parse_unit_t* parse_unit;
    tsc_environment_t* lexical_environment;
    uintptr_t code;
    tsc_generic_function_t construct;
    void* env;
    void* listener_identity;
    uint64_t listener_order;
} tsc_function_identity_key_t;
tsc_value_t tsc_value_function_named_kind(
    tsc_generic_function_t apply, tsc_generic_function_t construct, void* env,
    double length, tsc_str_t* name, tsc_function_identity_kind_t kind
);

typedef enum {
    TSC_INTRINSIC_DEFAULT_OBJECT_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_FUNCTION_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_GENERATOR_FUNCTION_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_ASYNC_FUNCTION_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_ASYNC_GENERATOR_FUNCTION_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_ARRAY_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_BOOLEAN_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_NUMBER_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_STRING_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_BIGINT_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_SYMBOL_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_DATE_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_DATA_VIEW_PROTOTYPE,
#define TSC_TYPED_ARRAY(name, width, format) TSC_INTRINSIC_DEFAULT_##name##_PROTOTYPE,
#include "tsc_typed_array.def"
#undef TSC_TYPED_ARRAY
    TSC_INTRINSIC_DEFAULT_ARRAY_BUFFER_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_SHARED_ARRAY_BUFFER_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_ITERATOR_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_TEXT_ENCODER_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_TEXT_DECODER_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_FS_DIRENT_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_CRYPTO_HASH_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_CRYPTO_HMAC_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_WEAK_MAP_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_WEAK_SET_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_WEAK_REF_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_FINALIZATION_REGISTRY_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_URL_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_URL_SEARCH_PARAMS_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_REGEXP_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_PROMISE_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_MAP_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_SET_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_ERROR_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_TYPE_ERROR_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_RANGE_ERROR_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_SYNTAX_ERROR_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_REFERENCE_ERROR_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_EVAL_ERROR_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_URI_ERROR_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_AGGREGATE_ERROR_PROTOTYPE,
    TSC_INTRINSIC_DEFAULT_SUPPRESSED_ERROR_PROTOTYPE,
} tsc_intrinsic_default_prototype_kind_t;

tsc_value_t tsc_value_get_prototype_from_constructor(
    tsc_value_t constructor, tsc_intrinsic_default_prototype_kind_t kind
);
bool tsc_value_is_regexp(tsc_value_t value);
tsc_realm_t* tsc_value_function_realm(tsc_value_t function);
tsc_value_t tsc_regexp_constructor_apply(void* env, tsc_value_t receiver, tsc_array_t* args);
tsc_value_t tsc_regexp_compile_apply(void* env, tsc_value_t receiver, tsc_array_t* args);

typedef struct {
    tsc_value_t target;
    void* target_keepalive;
    tsc_value_t bound_this;
    void* bound_this_keepalive;
    tsc_array_t* bound_args;
    void** bound_arg_keepalives;
} tsc_bound_function_env_t;

typedef struct tsc_function_identity {
    tsc_function_identity_kind_t kind;
    bool function_kind_initialized;
    /* ECMAScript functions retain the Realm in which they were created.
     * Calls and construction enter this context; bound functions retain the
     * Realm of their target through GetFunctionRealm. */
    tsc_realm_t* realm;
    tsc_parse_unit_t* parse_unit;
    tsc_environment_t* lexical_environment;
    tsc_value_t home_object;
    void* home_object_root;
    /* OrdinaryCreateFromConstructor resolves this intrinsic in newTarget's
     * Realm whenever newTarget.prototype is not an Object. */
    tsc_intrinsic_default_prototype_kind_t construct_default_prototype;
    bool is_html_dda;
    bool extensible;
    /* Most ECMAScript constructors expose an own `prototype` and allocate an
     * ordinary receiver before running [[Construct]].  Exotic constructors
     * such as %Proxy% do neither, so represent those semantics explicitly
     * instead of inferring them from the presence of a construct callback. */
    bool has_prototype_property;
    bool construct_allocates_receiver;
    bool derived_class_constructor;
    /* Non-strict ordinary (normal) function declarations and expressions,
     * including those the Function constructor creates: the only callables
     * whose Function.prototype.caller/arguments accessors read instead of
     * throwing (sec-forbidden-extensions; Node/V8 behaviour). */
    bool legacy_caller_receiver;
    /* Any non-strict source function (arrow, method, generator, ... included):
     * the callables Function.prototype.caller may report as a caller. */
    bool legacy_caller_value;
    bool func_prototype_writable;
    bool func_prototype_initialized;
    double length;
    tsc_str_t* name;
    /* Decoded SourceText pointer is retained by the canonical callable owner.
     * NULL denotes a host/native callable without available ECMAScript source. */
    tsc_str_t* source_text;
    tsc_value_t prototype;
    /* Function [[Prototype]] and the own `prototype` value are NaN-boxed.
     * Mirror their decoded pointers so a collection cannot reclaim either
     * object while the function identity still owns it. */
    void* prototype_gc_root;
    tsc_value_t func_prototype;
    void* func_prototype_gc_root;
    tsc_object_t* props;
    tsc_array_t* class_elements;
    tsc_array_t* class_private_names;
    /* Decorations of a class (tsc_class_decorations_t*), or NULL. */
    void* class_decorations;
    volatile tsc_value_t class_name_value;
    void* class_name_gc_root;
    bool class_name_initialized;
    tsc_value_t class_constructor_body;
    void* class_constructor_body_root;
    union {
        tsc_accessor_getter_t getter;
        tsc_accessor_setter_t setter;
        tsc_generic_function_t generic;
        struct {
            tsc_event_listener_fn_t fn;
            void* identity;
        } event_listener;
        struct {
            tsc_event_listener_fn_t fn;
            void* identity;
            uint64_t order;
        } event_raw_identity;
    } code;
    /* NULL for non-constructors.  Ordinary functions use code.generic as
     * their [[Construct]] body; built-ins opt in with this separate hook so
     * callability never implies constructability. */
    tsc_generic_function_t construct;
    void* env;
} tsc_function_identity_t;

bool tsc_value_is_html_dda(tsc_value_t value);
/* The non-strict normal function whose value-call frame sits directly below
 * the function's own most recent frame (bound-function frames are
 * transparent); null when the function has no frame, when its caller is a
 * built-in, strict or otherwise restricted callable, or when the call did
 * not go through a value-call frame. */
tsc_value_t tsc_function_legacy_caller(tsc_value_t function);
void tsc_function_define_legacy_properties(tsc_value_t function);
void tsc_value_mark_html_dda(tsc_value_t value);
tsc_object_t* tsc_object_new_with_prototype(tsc_value_t prototype);



struct tsc_shape {
    uint64_t shape_id;
    tsc_shape_t* parent;
    const tsc_str_t* transition_key;
    tsc_shape_t** transitions;
    size_t transitions_len;
    size_t transitions_cap;
};

typedef enum {
    TSC_PRIMITIVE_BOOLEAN = 1,
    TSC_PRIMITIVE_NUMBER = 2,
    TSC_PRIMITIVE_STRING = 3,
    TSC_PRIMITIVE_BIGINT = 4,
    TSC_PRIMITIVE_SYMBOL = 5,
} tsc_primitive_kind_t;

struct tsc_object {
    tsc_array_t* private_elements;
    bool is_abort_signal;
    bool is_abort_controller;
    bool is_event_emitter;
    bool is_event_target;
    bool is_event;
    size_t len;
    size_t cap;
    bool extensible;
    void* class_ptr;
    bool is_proxy;
    bool proxy_revoked;
    bool is_promise;
    struct tsc_generator* generator;
    tsc_iterator_record_t* async_from_sync_iterator;
    tsc_iterator_record_t* wrapped_iterator;
    struct tsc_iterator_helper* iterator_helper;
    bool is_date;
    bool is_regexp;
    bool is_weak_collection;
    bool is_crypto_digest;
    bool is_map;
    bool is_set;
    bool is_error;
    bool is_raw_json;
    bool is_arguments;
    bool is_array_iterator;
    bool is_collection_iterator;
    bool is_regexp_string_iterator;
    bool is_string_iterator;
    bool is_module_namespace;
    /* %Object.prototype% is an immutable prototype exotic object
     * (sec-immutable-prototype-exotic-objects): [[SetPrototypeOf]] succeeds
     * only for its current prototype. */
    bool immutable_prototype;
    bool is_typed_array;
    bool is_buffer;
    bool is_url;
    bool is_url_search_params;
    bool is_url_search_params_iterator;
    bool is_array_buffer;
    bool is_data_view;
    bool is_text_encoder;
    bool is_text_decoder;
    uint64_t shape_version;
    tsc_shape_t* shape;
    uint64_t object_id;
    tsc_value_t proxy_target;
    tsc_value_t proxy_handler;
    /* Keep tagged proxy slots conservatively rooted for Boehm GC. */
    void* proxy_target_root;
    void* proxy_handler_root;
    /* Canonical [[PrimitiveData]] storage for primitive wrapper objects.  The
     * companion pointer keeps any NaN-boxed pointer payload visible to the
     * conservative collector. */
    bool has_primitive_value;
    uint8_t primitive_kind;
    tsc_value_t primitive_value;
    void* primitive_value_root;
    /* For mapped arguments objects, index i optionally aliases one heap
     * parameter cell.  A NULL entry means the property is unmapped. */
    tsc_array_t* arguments_parameter_cells;
    tsc_value_t prototype;
    void* prototype_gc_root;
    tsc_object_prop_t* props;
    /* Hash index of props by key, built once an object has many properties
     * (object_find in tsc_object.c); NULL until then and after a delete. */
    struct tsc_object_key_index* key_index;
};

tsc_value_t tsc_iterator_prototype_value(void);
void tsc_iterator_install_helpers(tsc_object_t* prototype);
tsc_value_t tsc_iterator_concat_value(void);
tsc_value_t tsc_iterator_result(tsc_value_t value, bool done);
tsc_value_t tsc_value_species_constructor(tsc_value_t object, tsc_value_t default_constructor);

volatile tsc_value_t* tsc_object_arguments_mapped_cell(const tsc_object_t* object, const tsc_str_t* key);
void tsc_object_arguments_disconnect(tsc_object_t* object, const tsc_str_t* key);

tsc_shape_t* tsc_shape_new_unique(void);
tsc_shape_t* tsc_shape_new(tsc_shape_t* parent, const tsc_str_t* key);
void tsc_shape_add_transition(tsc_shape_t* parent, tsc_shape_t* child);
tsc_shape_t* tsc_shape_get_root(void);

typedef enum {
    TSC_PROMISE_PENDING,
    TSC_PROMISE_FULFILLED,
    TSC_PROMISE_REJECTED,
} tsc_promise_state_t;

typedef struct {
    void (*fn)(void*);
    void* env;
    void (*enqueue)(void (*fn)(void*), void* env);
} tsc_promise_callback_t;

struct tsc_promise {
    tsc_promise_state_t state;
    tsc_value_t result;
    /* Typed pointer payload, or the decoded GC root for a NaN-boxed result. */
    void* ptr_result;
    tsc_value_t (*box_pointer_result)(void*);
    tsc_promise_callback_t* callbacks;
    size_t callbacks_len;
    size_t callbacks_cap;
    /* One ordinary wrapper retains identity across typed/boxed transitions. */
    tsc_object_t* object;
};

typedef struct tsc_event_listener {
    tsc_str_t* event;
    tsc_event_listener_fn_t fn;
    void* env;
    void* identity;
    uint64_t order;
    bool once;
} tsc_event_listener_t;

struct tsc_event_emitter {
    tsc_native_object_owner_t object_owner;
    size_t len;
    size_t cap;
    uint64_t next_order;
    double max_listeners;
    bool has_own_max_listeners;
    bool paused;
    tsc_event_listener_t* listeners;
};

typedef struct tsc_dom_event_listener {
    tsc_str_t* type;
    tsc_event_target_listener_fn_t fn;
    void* env;
    tsc_value_t identity;
    void* identity_root;
    bool once, capture, passive, removed;
    struct tsc_dom_event_listener* next;
} tsc_dom_event_listener_t;

struct tsc_event_target {
    tsc_native_object_owner_t object_owner;
    tsc_dom_event_listener_t* listeners;
    tsc_dom_event_listener_t* tail;
};

struct tsc_event {
    tsc_native_object_owner_t object_owner;
    tsc_str_t* type;
    tsc_event_target_t* target;
    tsc_event_target_t* current_target;
    bool default_prevented;
    bool cancelable;
    bool in_passive_listener, dispatching;
};


typedef struct tsc_event_once_promise_env {
    tsc_event_emitter_t* emitter;
    tsc_str_t* event;
    tsc_promise_t* promise;
    tsc_object_t* signal;
    tsc_function_identity_t* abort_listener;
} tsc_event_once_promise_env_t;



tsc_function_identity_t* tsc_function_identity_lookup(const tsc_function_identity_key_t* key);
tsc_function_identity_t* tsc_function_identity_register(tsc_function_identity_t* identity);
void tsc_function_init_metadata(tsc_function_identity_t* entry, double length, tsc_str_t* name);
void tsc_function_identity_set_prototype(tsc_function_identity_t* entry, tsc_value_t prototype);
void tsc_function_identity_set_own_prototype(tsc_function_identity_t* entry, tsc_value_t prototype);
extern double g_event_emitter_default_max_listeners;
extern bool g_shape_diagnostics_enabled;

typedef enum {
    TSC_DYNAMIC_STAT_GET_PROP,
    TSC_DYNAMIC_STAT_GET_PROP_RECEIVER,
    TSC_DYNAMIC_STAT_SET_PROP,
    TSC_DYNAMIC_STAT_SET_PROP_RECEIVER,
    TSC_DYNAMIC_STAT_HAS_PROP,
    TSC_DYNAMIC_STAT_DELETE_PROP,
    TSC_DYNAMIC_STAT_OWN_KEYS,
    TSC_DYNAMIC_STAT_GET_OWN_PROPERTY_DESCRIPTOR,
    TSC_DYNAMIC_STAT_OBJECT_SHAPE_UPDATE,
    TSC_DYNAMIC_STAT_PROP_CACHE_HIT,
    TSC_DYNAMIC_STAT_PROP_CACHE_MISS,
    TSC_DYNAMIC_STAT_COUNT,
} tsc_dynamic_stat_kind_t;

void tsc_dynamic_stat_hit(tsc_dynamic_stat_kind_t kind);

// --- Inline Boxing ---
static inline tsc_value_t value_box(tsc_value_tag_t tag, uintptr_t payload) {
    const uint64_t raw_tag = (uint64_t)tag;
    const uint64_t extended = raw_tag >= 8 ? TSC_VALUE_EXTENDED_TAG_BIT : UINT64_C(0);
    return TSC_VALUE_BOX_MASK |
        extended |
        ((uint64_t)payload & TSC_VALUE_PAYLOAD_MASK) |
        (raw_tag & TSC_VALUE_TAG_MASK);
}

/* Boehm kind of program storage, whose words may be NaN-boxed (-1 before first use or without GC). */
int tsc_gc_boxed_storage_kind(void);
/* Set once the WeakMap/WeakSet ephemeron collector owns the mark-end event;
 * it then calls tsc_function_identity_mark_end after its own pass. */
extern bool tsc_weak_collector_installed;
void tsc_function_identity_mark_end(void);

static inline bool value_is_box(tsc_value_t v) {
    return (v & TSC_VALUE_BOX_MASK) == TSC_VALUE_BOX_MASK;
}

static inline tsc_value_tag_t value_tag(tsc_value_t v) {
    return (tsc_value_tag_t)(
        (v & TSC_VALUE_TAG_MASK) |
        ((v & TSC_VALUE_EXTENDED_TAG_BIT) ? UINT64_C(8) : UINT64_C(0))
    );
}

static inline void* value_ptr(tsc_value_t v) {
    return (void*)(uintptr_t)((v & TSC_VALUE_PAYLOAD_MASK) & ~UINT64_C(0x7));
}

static inline bool value_is_null_value(tsc_value_t v) {
    return value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_NULL;
}

static inline bool value_is_object_value(tsc_value_t v) {
    return value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT;
}

static inline bool value_is_valid_prototype(tsc_value_t v) {
    return value_is_null_value(v) || (
        value_is_box(v) &&
        (
            value_tag(v) == TSC_VALUE_TAG_OBJECT ||
            value_tag(v) == TSC_VALUE_TAG_ARRAY ||
            value_tag(v) == TSC_VALUE_TAG_FUNCTION
        )
    );
}



/* ECMAScript WhiteSpace and LineTerminator are one code-unit partition. */
static inline bool tsc_is_whitespace_unit(uint16_t unit) {
    return unit == 0x0009 || unit == 0x000a || unit == 0x000b || unit == 0x000c ||
        unit == 0x000d || unit == 0x0020 || unit == 0x00a0 || unit == 0x1680 ||
        (unit >= 0x2000 && unit <= 0x200a) || unit == 0x2028 || unit == 0x2029 ||
        unit == 0x202f || unit == 0x205f || unit == 0x3000 || unit == 0xfeff;
}
tsc_str_t* tsc_regexp_source(const tsc_regexp_t* regexp);

// --- Hash & Map Helpers ---
#define TSC_BKT_EMPTY     ((size_t)-1)
#define TSC_BKT_TOMBSTONE ((size_t)-2)

bool tsc_value_same_value_zero(tsc_value_t a, tsc_value_t b);

static inline bool key_eq(tsc_key_kind_t kk, size_t ks, const void* a, const void* b) {
    switch (kk) {
        case TSC_KEY_NUM: {
            double x, y; memcpy(&x, a, sizeof x); memcpy(&y, b, sizeof y);
            return x == y || (isnan(x) && isnan(y));
        }
        case TSC_KEY_STR: {
            tsc_str_t *x, *y; memcpy(&x, a, sizeof x); memcpy(&y, b, sizeof y);
            return tsc_str_eq(x, y);
        }
        case TSC_KEY_PTR: {
            void *x, *y; memcpy(&x, a, sizeof x); memcpy(&y, b, sizeof y);
            return x == y;
        }
        case TSC_KEY_BOOL: {
            bool x, y; memcpy(&x, a, sizeof x); memcpy(&y, b, sizeof y);
            return x == y;
        }
        case TSC_KEY_VALUE: {
            tsc_value_t x, y; memcpy(&x, a, sizeof x); memcpy(&y, b, sizeof y);
            return tsc_value_same_value_zero(x, y);
        }
    }
    (void)ks;
    return memcmp(a, b, ks) == 0;
}

/* SplitMix64 finalizer — fast, good distribution for 64-bit ints. */
static inline uint64_t splitmix64_mix(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

/* Monotonic id allocation: atomic only in TSC_THREADS builds. */
#ifdef TSC_THREADS
#  define TSC_ID_INC(counter) __atomic_add_fetch(&(counter), 1, __ATOMIC_RELAXED)
#else
#  define TSC_ID_INC(counter) (++(counter))
#endif

static inline uint64_t tsc_str_cached_hash(const tsc_str_t* s) {
    if (s->symbol_key) {
        uint64_t h = splitmix64_mix(s->symbol_key->id ^ 0x53594d424f4cULL);
        return h == 0 ? 1 : h;
    }
#ifdef TSC_THREADS
    /* The cached hash is idempotent, so racing writers all store the same
     * value; relaxed atomics just keep the load/store untorn. */
    uint64_t h = __atomic_load_n(&((tsc_str_t*)s)->hash, __ATOMIC_RELAXED);
    if (h != 0) return h;
    h = tsc_str_semantic_hash(s);
    if (h == 0) h = 1;
    __atomic_store_n(&((tsc_str_t*)s)->hash, h, __ATOMIC_RELAXED);
    return h;
#else
    uint64_t h = s->hash;
    if (h != 0) return h;
    h = tsc_str_semantic_hash(s);
    if (h == 0) h = 1;
    ((tsc_str_t*)s)->hash = h;
    return h;
#endif
}

static inline uint64_t num_hash(double x) {
    if (isnan(x)) return splitmix64_mix(0x7ff8000000000000ULL);
    if (x == 0.0) x = 0.0; /* normalize -0 to +0 */
    if (x >= -9007199254740991.0 && x <= 9007199254740991.0) {
        int64_t i = (int64_t)x;
        if ((double)i == x) {
            return (uint64_t)i * 11400714819323198485ULL;
        }
    }
    uint64_t bits; memcpy(&bits, &x, sizeof bits);
    return splitmix64_mix(bits);
}

static inline bool num_eq(double x, double y) {
    return x == y || (isnan(x) && isnan(y));
}



// --- JSON Parser Struct ---
typedef struct json_parser {
    const char* s;
    size_t len;
    size_t pos;
    bool error;
} json_parser_t;

// --- Missing Declarations ---
bool tsc_object_define_desc(tsc_object_t* o, tsc_str_t* key, tsc_value_t value, bool has_value, bool writable, bool has_writable, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);

// --- Function Declarations ---
tsc_value_t tsc_function_default_prototype(void);
tsc_value_t tsc_value_bind_function(tsc_value_t target, tsc_value_t bound_this, tsc_array_t* bound_args);
tsc_value_t tsc_value_function_generic_arity(tsc_generic_function_t fn, void* env, double length);
tsc_value_t tsc_value_function_generic_named(tsc_generic_function_t fn, void* env, double length, tsc_str_t* name);
tsc_value_t tsc_value_function_class_named(tsc_generic_function_t construct, void* env, double length, tsc_str_t* name);
void tsc_value_class_add_element(tsc_value_t constructor, tsc_str_t* key, tsc_value_t initializer, bool is_static, bool is_block, bool inferred_name);
void tsc_value_class_initialize_elements(tsc_value_t constructor, tsc_value_t receiver, bool is_static);
volatile tsc_value_t* tsc_value_class_name_value(tsc_value_t constructor);
void** tsc_value_class_name_root(tsc_value_t constructor);
bool* tsc_value_class_name_initialized(tsc_value_t constructor);
void tsc_value_class_set_constructor_body(tsc_value_t constructor, tsc_value_t body);
tsc_value_t tsc_value_class_construct_body(tsc_value_t constructor, tsc_value_t receiver, tsc_array_t* arguments);


tsc_value_t tsc_value_function_closure_named(tsc_generic_function_t fn, void* env, double length, tsc_str_t* name);
tsc_value_t tsc_value_function_builtin_named(tsc_generic_function_t fn, void* env, double length, tsc_str_t* name);
tsc_value_t value_event_listener_identity(tsc_event_listener_fn_t fn, void* env, void* identity);
tsc_value_t value_event_raw_listener_identity(tsc_event_listener_fn_t fn, void* env, void* identity, uint64_t order, bool once);
bool str_lit_eq(const tsc_str_t* s, const char* lit);
bool process_stream_write(FILE* f, const tsc_str_t* data);
bool process_stream_write_bytes(FILE* f, const uint8_t* data, size_t len);
bool tsc_value_array_set_length(tsc_array_t* a, tsc_value_t value);
tsc_array_t* value_array_keys(const tsc_array_t* src, bool include_length);
tsc_array_t* value_array_values(const tsc_array_t* src);
tsc_array_t* value_string_keys(const tsc_str_t* src, bool include_length);
tsc_value_t value_descriptor_from_array_index(const tsc_array_t* src, size_t idx);
tsc_value_t value_descriptor_from_array_length(const tsc_array_t* src);
tsc_value_t value_descriptor_from_array_key(const tsc_array_t* src, const tsc_str_t* key);
tsc_value_t value_descriptor_from_string_index(const tsc_str_t* src, size_t idx);
tsc_value_t value_descriptor_from_string_length(const tsc_str_t* src);
tsc_value_t value_descriptor_from_string_key(const tsc_str_t* src, const tsc_str_t* key);
tsc_value_t value_descriptor_from_function_key(const tsc_function_identity_t* fn, const tsc_str_t* key);
typedef enum {
#define TSC_DESCRIPTOR_FIELD(id, name, length) TSC_DESCRIPTOR_##id,
#include "tsc_descriptor_fields.def"
#undef TSC_DESCRIPTOR_FIELD
    TSC_DESCRIPTOR_FIELD_COUNT
} tsc_descriptor_field_t;
#define TSC_DESCRIPTOR_BIT(id) (UINT32_C(1) << TSC_DESCRIPTOR_##id)
typedef struct {
    uint32_t present;
    tsc_value_t values[TSC_DESCRIPTOR_FIELD_COUNT];
} tsc_descriptor_record_t;
/* Applies a descriptor record directly (no ToPropertyDescriptor on an ordinary object). */
bool tsc_value_define_property_record(tsc_value_t v, tsc_str_t* key, const tsc_descriptor_record_t* record);
tsc_value_t tsc_descriptor_record_object(const tsc_descriptor_record_t* record);
bool tsc_descriptor_own_field(tsc_value_t descriptor, tsc_descriptor_field_t field, tsc_value_t* value);
tsc_value_t value_descriptor_from_prop(const tsc_object_prop_t* prop);
void object_order_ordinary_keys(tsc_array_t* keys);
tsc_value_t object_prop_data_value(const tsc_object_t* owner, const tsc_object_prop_t* prop);
double value_slice_arg(tsc_value_t v, double fallback);
size_t value_array_forward_start(size_t len, double from_index);
bool value_array_last_start(size_t len, double from_index, size_t* out);
tsc_str_t* value_join_part(tsc_value_t v);
uint32_t split_limit_from_value(tsc_value_t limit);
tsc_array_t* value_array_from_string_array(const tsc_array_t* strings);
tsc_str_t* str_alloc(size_t len);
const uint16_t* tsc_str_utf16_units(const tsc_str_t* string, size_t* len_out);
tsc_str_t* tsc_str_from_units_range(const uint16_t* units, size_t start, size_t count);
uint16_t to_uint16_code_unit(double n);
size_t utf8_len_for_code_point(uint32_t cp);
size_t write_utf8_code_point(char* out, uint32_t cp);
bool decode_utf8_at(const tsc_str_t* s, size_t pos, uint32_t* cp, size_t* adv);
bool is_high_surrogate(uint16_t u);
bool is_low_surrogate(uint16_t u);
uint32_t surrogate_pair_to_code_point(uint16_t hi, uint16_t lo);
uint32_t to_valid_code_point(double n);
int64_t string_clamped_position(double value, int64_t len);
int64_t substring_index(double value, int64_t len);
int64_t substr_start_index(double value, int64_t len);
int64_t substr_count(double value, int64_t remaining);
uint32_t split_limit_from_num(double limit);
bool tsc_str_is_length_key(const tsc_str_t* key);
bool tsc_str_array_index(const tsc_str_t* key, size_t* out);
void object_reserve(tsc_object_t* o, size_t cap);
ssize_t object_find(const tsc_object_t* o, const tsc_str_t* key);
bool tsc_proxy_trap_is_callable(tsc_value_t trap);
bool tsc_proxy_chain_has_revoked(tsc_value_t v);
void tsc_proxy_require_callable_trap(tsc_value_t trap, const char* message);

const tsc_object_t* object_prototype_object(const tsc_object_t* o);
const tsc_object_prop_t* object_find_chain_prop(const tsc_object_t* o, const tsc_str_t* key);
bool value_set_receiver_own_data(tsc_value_t receiver, tsc_str_t* key, tsc_value_t value);
bool object_chain_contains(tsc_value_t prototype, const tsc_object_t* needle);
bool tsc_value_chain_contains(tsc_value_t prototype, tsc_value_t needle);
bool tsc_value_ordinary_chain_contains(tsc_value_t prototype, tsc_value_t needle);
void jp_ws(json_parser_t* p);
bool jp_lit(json_parser_t* p, const char* lit);
tsc_str_t* jp_string(json_parser_t* p);
tsc_value_t jp_number(json_parser_t* p);
uint64_t key_hash(tsc_key_kind_t kk, const void* k);
void map_rebuild_buckets(tsc_map_t* m, size_t new_bucket_cap);
void map_grow_ordered(tsc_map_t* m, size_t want);
size_t map_lookup(const tsc_map_t* m, const void* k, size_t* slot_out);
size_t map_lookup_str(const tsc_map_t* m, const tsc_str_t* k, size_t* slot_out);
void set_rebuild_buckets(tsc_set_t* s, size_t new_bucket_cap);
void set_grow_ordered(tsc_set_t* s, size_t want);
size_t set_lookup(const tsc_set_t* s, const void* v, size_t* slot_out);
size_t set_lookup_num(const tsc_set_t* s, double v, size_t* slot_out);
uint32_t tsc_to_uint32(double n);
int32_t tsc_to_int32(double n);
int32_t tsc_int32_from_uint32(uint32_t u);
int32_t tsc_shift_right_int32(int32_t value, uint32_t shift);
tsc_bigint_t* bigint_alloc(void);
const char* bigint_digits_for(const char* s, int* base);
void replace_append(char** out, size_t* pos, size_t* cap, const char* data, size_t len);
uint8_t byte_from_double(double n);
tsc_buffer_t* buffer_alloc_len(size_t len);
int hex_value(unsigned char c);
bool buffer_encoding_is_utf8(const tsc_str_t* encoding);
bool buffer_encoding_is_base64(const tsc_str_t* encoding);
bool buffer_encoding_is_latin1(const tsc_str_t* encoding);
bool buffer_encoding_is_ascii(const tsc_str_t* encoding);
size_t buffer_index(double raw, size_t len);
int base64_value(unsigned char c);
void base64_decode_group(tsc_buffer_t* out, size_t* pos, const int* q, int qlen);
tsc_buffer_t* buffer_from_base64(const tsc_str_t* input);
tsc_str_t* str_from_base64_bytes(const uint8_t* data, size_t len);
double buffer_index_of_bytes(const tsc_buffer_t* b, const uint8_t* needle, size_t needle_len, double offset);
double buffer_last_index_of_bytes(const tsc_buffer_t* b, const uint8_t* needle, size_t needle_len, double offset);
double child_now_millis(void);
void child_apply_env(const tsc_array_t* env);
bool child_has_id_option(double value);
int child_apply_ids(double uid, double gid);
size_t child_max_buffer_limit(double max_buffer);
void child_capture_append(uint8_t** data, size_t* len, size_t* cap, const uint8_t* chunk, size_t n);
void child_capture_append_limited(uint8_t** data, size_t* len, size_t* cap, const uint8_t* chunk, size_t n, size_t max_len, bool* exceeded);
tsc_str_t* child_capture_string(const uint8_t* data, size_t len);
tsc_str_t* child_signal_name(int sig);
tsc_str_t* child_errno_name(int err);
tsc_str_t* child_shell_quote_arg(const tsc_str_t* arg);
tsc_array_t* child_shell_args(const tsc_str_t* command, const tsc_array_t* args);
tsc_str_t* str_from_range(const char* data, size_t start, size_t end);
size_t find_byte(const char* data, size_t start, size_t end, char needle);
size_t first_of_url_tail(const char* data, size_t start, size_t end);
tsc_str_t* tsc_url_resolve_base(const tsc_str_t* input, const tsc_str_t* base);
int tsc_dns_lookup_ai_flags(double hints);
tsc_value_t value_accessor_getter_identity(tsc_accessor_getter_t getter, void* env);
tsc_value_t value_accessor_setter_identity(tsc_accessor_setter_t setter, void* env);
tsc_value_t tsc_value_dynamic_accessor_getter(void* env, tsc_value_t receiver);
bool tsc_value_dynamic_accessor_setter(void* env, tsc_value_t receiver, tsc_value_t value);
double value_as_num(tsc_value_t v);
void console_write_str(FILE* f, const tsc_str_t* s);
void console_write(FILE* f, size_t n, va_list ap);
char* cstr_dup(const tsc_str_t* s);
/* Host C-string boundary: subjects are Node's "argument 'name'" or
 * "property 'options.name'" phrases used in ERR_INVALID_ARG_VALUE messages. */
typedef enum { TSC_OS_TEXT_STRING, TSC_OS_TEXT_PATH, TSC_OS_TEXT_FLAGS } tsc_os_text_kind_t;
bool tsc_os_text_valid(const tsc_str_t* s);
tsc_value_t tsc_os_nul_error(const tsc_str_t* s, const char* subject, tsc_os_text_kind_t kind);
tsc_value_t tsc_os_nul_error_subject(const tsc_str_t* s, tsc_str_t* subject, tsc_os_text_kind_t kind);
void tsc_os_text_check(const tsc_str_t* s, const char* subject, tsc_os_text_kind_t kind);
char* tsc_os_cstr(const tsc_str_t* s, const char* subject, tsc_os_text_kind_t kind);
void fs_kind_from_mode(mode_t mode, bool* is_file, bool* is_directory, bool* is_symbolic_link, bool* is_block_device, bool* is_character_device, bool* is_fifo, bool* is_socket);
double fs_timespec_to_ms(time_t sec, long nsec);
double fs_stat_atime_ms(const struct stat* st);
double fs_stat_mtime_ms(const struct stat* st);
double fs_stat_ctime_ms(const struct stat* st);
double fs_stat_birthtime_ms(const struct stat* st);
void fs_stats_fill(tsc_fs_stats_t* out, const struct stat* st);
typedef struct tsc_fs_dirent tsc_fs_dirent_t;
tsc_fs_dirent_t* fs_dirent_from_path(const char* dir_path, const char* name);
char* fs_join_path(const char* left, const char* right);
void fs_write_bytes_opts_mode(const tsc_str_t* path, const uint8_t* data, size_t len, bool append, bool exclusive, bool update, double file_mode, bool flush, const char* label);
void fs_write_bytes_opts(const tsc_str_t* path, const uint8_t* data, size_t len, bool append, bool exclusive, const char* label);
void fs_write_bytes(const tsc_str_t* path, const uint8_t* data, size_t len, const char* mode, const char* label);
struct timespec fs_seconds_to_timespec(double seconds);
void fs_utimes_path_sync(const tsc_str_t* path, double atime, double mtime, int flags, const char* message);
mode_t fs_mode_from_double(double mode);
void fs_mkdir_one_sync(const tsc_str_t* path, mode_t mode, const char* message);
int mkdir_recursive_cstr(const char* path, mode_t mode);
int rm_recursive_cstr(const char* path, bool force);
char* fs_join_path_cstr(const char* base, const char* name);
int fs_copy_file_bytes_cstr(const char* src, const char* dest, bool force, bool error_on_exist, int copy_flags, bool preserve_timestamps);
char* fs_readlink_alloc_cstr(const char* path);
int fs_copy_symlink_cstr(const char* src, const char* dest, bool force, bool error_on_exist, bool verbatim_symlinks);
int fs_cp_recursive_cstr(const char* src, const char* dest, bool recursive, bool force, bool error_on_exist, bool dereference, bool verbatim_symlinks, int copy_flags, bool preserve_timestamps);
void fs_readdir_recursive_into(const char* root, const char* rel, tsc_array_t* out);
void fs_readdir_recursive_buffer_into(const char* root, const char* rel, tsc_array_t* out);
double date_millis_part(const tsc_date_t* d);
tsc_str_t* path_str_slice(const tsc_str_t* p, size_t start, size_t len);
tsc_str_t* path_get_string_prop(tsc_value_t object, const char* key, size_t key_len);
void event_emitter_reserve(tsc_event_emitter_t* ee, size_t cap);
tsc_array_t* event_args_copy_as_values(tsc_array_t* args);
void event_once_promise_resolve_listener(void* env, tsc_event_emitter_t* emitter, tsc_array_t* args);
void event_once_promise_reject_listener(void* env, tsc_event_emitter_t* emitter, tsc_array_t* args);

/* ------------- Canonical ECMAScript RegExp engine (UTF-16 units) -------------
 * One parsed representation shared by every consumer (exec/test/match/
 * search/replace/split). Patterns compile from canonical UTF-16 code units;
 * matching reports code-unit offsets. Implemented in runtime/tsc_regexp.c. */
typedef struct {
    bool global;
    bool ignore_case;
    bool multiline;
    bool dot_all;
    bool sticky;
    bool unicode;
    bool unicode_sets;
    bool has_indices;
} tsc_re_flags_t;

typedef struct tsc_re_compiled tsc_re_compiled_t;

typedef struct {
    int code;
    size_t offset;
} tsc_re_error_t;

#define TSC_RE_OK 0
#define TSC_RE_ERR_SYNTAX 1
#define TSC_RE_ERR_FLAGS 2

/* Validates a flags string into tsc_re_flags_t; returns TSC_RE_OK or
 * TSC_RE_ERR_FLAGS (unknown, duplicated, or u+v combined). */
int tsc_re_parse_flags(const uint16_t* units, size_t len, tsc_re_flags_t* out);
/* Capture buffer: 2 * (group_count + 1) unit offsets; SIZE_MAX marks unset. */
tsc_re_compiled_t* tsc_re_compile(
    const uint16_t* pattern,
    size_t pattern_len,
    tsc_re_flags_t flags,
    tsc_re_error_t* error
);
size_t tsc_re_group_count(const tsc_re_compiled_t* re);
size_t tsc_re_named_count(const tsc_re_compiled_t* re);
bool tsc_re_named_at(const tsc_re_compiled_t* re, size_t position, const size_t* captures,
    const char** name, size_t* name_len, size_t* group_index);
/* Returns its participating capture (first unset index when none participate),
 * or SIZE_MAX when the UTF-8 name is absent. */
size_t tsc_re_named_group(
    const tsc_re_compiled_t* re,
    const char* name,
    size_t name_len,
    const size_t* captures
);
tsc_value_t tsc_regexp_exec_apply(void* env, tsc_value_t receiver, tsc_array_t* args);
tsc_value_t tsc_regexp_test_apply(void* env, tsc_value_t receiver, tsc_array_t* args);
tsc_value_t tsc_regexp_match_apply(void* env, tsc_value_t receiver, tsc_array_t* args);
tsc_value_t tsc_regexp_search_apply(void* env, tsc_value_t receiver, tsc_array_t* args);
tsc_value_t tsc_regexp_replace_apply(void* env, tsc_value_t receiver, tsc_array_t* args);
tsc_value_t tsc_regexp_split_apply(void* env, tsc_value_t receiver, tsc_array_t* args);
tsc_value_t tsc_regexp_match_all_apply(void* env, tsc_value_t receiver, tsc_array_t* args);
tsc_value_t tsc_value_to_object(tsc_value_t value);
tsc_str_t* tsc_string_get_substitution(const tsc_str_t* matched, const tsc_str_t* string,
    size_t position, const tsc_array_t* captures, tsc_value_t named, const tsc_str_t* replacement);
/* Match the compiled pattern at exactly `start`; on success writes the
 * overall [match_start, match_end) span plus captures into cap_out. */
bool tsc_re_match_at(
    const tsc_re_compiled_t* re,
    const uint16_t* units,
    size_t units_len,
    size_t start,
    size_t* cap_out,
    size_t* match_start,
    size_t* match_end
);

bool tsc_integer_indexed_key(const tsc_object_t* object, const tsc_str_t* key, double* index);
typedef enum {TSC_NUMERIC_SIGNED, TSC_NUMERIC_UNSIGNED, TSC_NUMERIC_FLOAT,
    TSC_NUMERIC_BIG_SIGNED, TSC_NUMERIC_BIG_UNSIGNED, TSC_NUMERIC_CLAMPED} tsc_numeric_format_t;
typedef enum {
#define TSC_TYPED_ARRAY(name, width, format) TSC_ELEMENT_##name,
#include "tsc_typed_array.def"
#undef TSC_TYPED_ARRAY
    TSC_ELEMENT_COUNT
} tsc_element_kind_t;
typedef struct {tsc_array_buffer_t* buffer; size_t offset, length; bool tracking; tsc_element_kind_t kind;} tsc_typed_array_t;
typedef struct {uint8_t* data; size_t length; bool valid;} tsc_typed_array_witness_t;
uint64_t tsc_numeric_number_to_bits(double, tsc_numeric_format_t, size_t);
tsc_value_t tsc_numeric_bits_to_value(uint64_t, tsc_numeric_format_t, size_t);
tsc_typed_array_witness_t tsc_typed_array_witness(const tsc_typed_array_t*);
typedef struct { tsc_array_buffer_t* backing; uint8_t* data; size_t length, offset; bool valid; } tsc_byte_source_t;
tsc_byte_source_t tsc_value_byte_source(tsc_value_t value, bool allow_array_buffer);
tsc_value_t tsc_typed_array_constructor_value(tsc_element_kind_t);
tsc_value_t tsc_typed_array_prototype_value(tsc_element_kind_t);
tsc_value_t tsc_typed_array_element_get(const tsc_object_t*, size_t);
void tsc_typed_array_element_set(tsc_object_t*, double, tsc_value_t);
bool tsc_typed_array_fixed_length(const tsc_object_t*);
tsc_value_t tsc_typed_array_create_from_constructor(tsc_value_t, tsc_array_t*);
typedef struct {
    tsc_object_t* object;
    tsc_array_buffer_t* buffer;
    size_t offset, length, width;
    tsc_numeric_format_t format;
    tsc_element_kind_t kind;
} tsc_integer_typed_array_record_t;
tsc_integer_typed_array_record_t tsc_typed_array_atomic_record(tsc_value_t value, bool waitable);
void tsc_typed_array_atomic_revalidate(const tsc_integer_typed_array_record_t* record, size_t index);
typedef enum {
#define TSC_ATOMICS_MEMBER(name, operation, arity) TSC_ATOMIC_##operation,
#include "tsc_atomics.def"
#undef TSC_ATOMICS_MEMBER
} tsc_atomic_operation_t;
uint64_t tsc_atomic_word_update(uint8_t* bytes, size_t width, tsc_atomic_operation_t operation, uint64_t expected, uint64_t replacement);
bool tsc_atomic_word_lock_free(size_t width);
typedef struct tsc_atomic_waiter tsc_atomic_waiter_t;
typedef enum {TSC_WAIT_PENDING,TSC_WAIT_NOT_EQUAL,TSC_WAIT_TIMED_OUT,TSC_WAIT_OK} tsc_atomic_wait_status_t;
tsc_atomic_waiter_t* tsc_atomic_waiter_new(void* block, uint8_t* bytes, size_t offset, size_t width, uint64_t expected, double timeout, tsc_promise_t* promise);
tsc_atomic_wait_status_t tsc_atomic_waiter_begin(tsc_atomic_waiter_t* waiter);
tsc_atomic_wait_status_t tsc_atomic_waiter_suspend(tsc_atomic_waiter_t* waiter);
void tsc_atomic_waiter_schedule(tsc_atomic_waiter_t* waiter);
size_t tsc_atomic_waiter_notify(void* block, size_t offset, double count);
size_t tsc_atomic_waiter_count(void* block, size_t offset);
void tsc_atomics_set_can_block(bool value);
void tsc_atomics_schedule_completions(void);
bool tsc_atomics_has_completions(void);
void tsc_atomics_idle_wait(double delay);
size_t tsc_runtime_suspend(void);
void tsc_runtime_resume(size_t depth);
void tsc_agent_checkpoint(void);
void tsc_runtime_wake_event_loop(void);
double tsc_set_timeout_unbounded(tsc_timeout_fn_t fn, void* env, double delay);
void tsc_value_sort_values(tsc_array_t*, tsc_value_t, bool numeric);
tsc_value_t tsc_value_stringify_indexed_range(tsc_value_t, size_t, tsc_value_t, bool locale);
bool tsc_integer_indexed_valid(const tsc_object_t* object, double index);
size_t tsc_integer_indexed_length(const tsc_object_t* object);
tsc_value_t tsc_integer_indexed_get(const tsc_object_t* object, double index);
void tsc_integer_indexed_set(tsc_object_t* object, double index, tsc_value_t value);

void tsc_weak_job_checkpoint(void);

/* Unicode case data from the pinned Unicode Character Database tables
 * (runtime/tsc_unicode_data.h), independent of the host ICU version.
 * Implemented in runtime/tsc_regexp.c. */
uint32_t tsc_unicode_simple_fold(uint32_t cp);
/* The full (Unicode Default Case Conversion) mapping of one code point,
 * without context: at most three code points written to out. */
size_t tsc_unicode_full_case(uint32_t cp, bool upper, uint32_t out[3]);
bool tsc_unicode_cased(uint32_t cp);
bool tsc_unicode_case_ignorable(uint32_t cp);
uint32_t tsc_unicode_final_sigma(void);
uint32_t tsc_unicode_final_sigma_lower(void);
/* Unicode normalization (UAX #15) of a code point sequence: NFD when
 * compose is false, NFC when true; compat selects NFKD/NFKC. Returns a
 * GC-owned code point array and its length in *out_len. */
uint32_t* tsc_unicode_normalize(const uint32_t* input, size_t len, bool compat, bool compose, size_t* out_len);

#endif

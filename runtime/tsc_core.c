#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tsc_internal.h"
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>

/* The function identity registry maps (code, environment, ...) to the one
 * function object for that pair. It lives in pointer-free memory and each
 * identity slot is a disappearing link, so the registry never keeps a
 * function or its environment alive: an unreachable identity is
 * unobservable and is simply re-created on the next request. `occupied`
 * keeps probe chains intact over slots the collector has cleared. */
typedef struct {
    tsc_function_identity_key_t key;
    tsc_function_identity_t* identity;
    bool occupied;
} tsc_function_identity_entry_t;

typedef struct {
    tsc_next_tick_fn_t fn;
    void* env;
} tsc_next_tick_entry_t;
typedef struct {
    tsc_microtask_fn_t fn;
    void* env;
} tsc_microtask_entry_t;
typedef struct {
    tsc_immediate_fn_t fn;
    void* env;
    double id;
    bool canceled;
    bool referenced;
} tsc_immediate_entry_t;
typedef struct {
    tsc_timeout_fn_t fn;
    void* env;
    double id;
    bool canceled;
    bool is_interval;
    bool refed;
    double delay_ms;
    double trigger_ms;
} tsc_timeout_entry_t;
typedef struct tsc_agent_storage_entry {
    const void* key;
    size_t size;
    void* value;
    struct tsc_agent_storage_entry* next;
} tsc_agent_storage_entry_t;
struct tsc_agent {
    tsc_agent_storage_entry_t* storage;
    tsc_realm_t* realm;
    tsc_function_identity_entry_t* function_identity_entries;
    tsc_function_identity_t** function_identity_strong;
    size_t function_identity_count,function_identity_capacity;
    struct tsc_agent* identity_owner;
    tsc_parse_unit_t* parse_unit;
    tsc_environment_t* environment;
    struct tsc_callee_frame* callee;
    tsc_try_frame_t* try_top;
    tsc_call_activation_t* activation_top;
    tsc_throw_completion_t current_throw;
    tsc_next_tick_entry_t* next_tick_queue;
    tsc_microtask_entry_t* microtask_queue;
    tsc_immediate_entry_t* immediate_queue;
    tsc_timeout_entry_t* timeout_queue;
    size_t next_tick_len,next_tick_cap,microtask_len,microtask_cap;
    size_t immediate_len,immediate_cap,timeout_len,timeout_cap;
    double next_timer_id;
    double timer_now;
    bool timer_now_set;
    uint64_t module_async_evaluation_count;
    bool owns_jobs,can_block,retired;
    bool held;
    struct tsc_agent* next;
};
static tsc_agent_t *g_agents,*g_main_agent;
static _Thread_local tsc_agent_t* g_current_agent;
static pthread_mutex_t g_agent_mutex=PTHREAD_MUTEX_INITIALIZER;
static tsc_agent_t* agent_allocate(bool independent){
    tsc_agent_t* agent=TSC_GC_MALLOC(sizeof(*agent));memset(agent,0,sizeof(*agent));
    agent->owns_jobs=independent;agent->can_block=true;agent->next_timer_id=1;
    pthread_mutex_lock(&g_agent_mutex);agent->next=g_agents;g_agents=agent;
    if(!g_main_agent)g_main_agent=agent;
    agent->identity_owner=independent?agent:g_main_agent;
    if(!independent&&g_main_agent!=agent)agent->realm=g_main_agent->realm;
    pthread_mutex_unlock(&g_agent_mutex);return agent;
}
tsc_agent_t* tsc_agent_current(void){if(!g_current_agent)g_current_agent=agent_allocate(false);return g_current_agent;}
tsc_agent_t* tsc_agent_new(void){return agent_allocate(true);}
tsc_agent_t* tsc_agent_swap(tsc_agent_t* agent){
    if(agent&&agent->retired)tsc_panic("Cannot enter a retired runtime agent");
    tsc_agent_t* previous=g_current_agent;g_current_agent=agent;return previous;
}
bool tsc_agent_owns_jobs(void){return tsc_agent_current()->owns_jobs;}
/* Program storage holds emitted globals, most of them NaN-boxed tsc_value_t.
 * A conservative scan does not recognise a boxed word as a pointer, so this
 * block is allocated from an object kind whose mark procedure decodes every
 * boxed word (and still treats raw words as candidate pointers). A global is
 * then traced no matter which emission path stored it; the per-store
 * companion roots remain as a second line. */
#ifndef TSC_NO_GC
#include <gc/gc_mark.h>
static int tsc_boxed_storage_kind = -1;
static struct GC_ms_entry* tsc_boxed_storage_mark(GC_word* addr, struct GC_ms_entry* top, struct GC_ms_entry* limit, GC_word env) {
    (void)env;
    size_t words = GC_size(addr) / sizeof(GC_word);
    for (size_t i = 0; i < words; i++) {
        tsc_value_t word = (tsc_value_t)addr[i];
        void* candidate = value_is_box(word) ? tsc_value_gc_root(word) : (void*)addr[i];
        top = GC_MARK_AND_PUSH(candidate, top, limit, (void**)(addr + i));
    }
    return top;
}
int tsc_gc_boxed_storage_kind(void) { return tsc_boxed_storage_kind; }
static pthread_once_t tsc_boxed_storage_once = PTHREAD_ONCE_INIT;
static void tsc_boxed_storage_install(void) {
    GC_init();
    tsc_boxed_storage_kind = (int)GC_new_kind(GC_new_free_list(), GC_MAKE_PROC(GC_new_proc(tsc_boxed_storage_mark), 0), 0, 1);
}
void* tsc_gc_try_malloc_traced(size_t size) {
    (void)pthread_once(&tsc_boxed_storage_once, tsc_boxed_storage_install);
    return GC_generic_malloc(size, tsc_boxed_storage_kind);
}
#ifdef TSC_GC_STRESS
void tsc_gc_stress_tick(void) {
    static TSC_TLS unsigned long allocations;
    static TSC_TLS bool collecting;
    /* Finalizers and collection callbacks may allocate. */
    if (collecting || ++allocations % (unsigned long)(TSC_GC_STRESS) != 0) return;
    collecting = true;
    GC_gcollect();
    collecting = false;
}
#endif
void* tsc_gc_malloc_traced(size_t size) {
    TSC_GC_STRESS_TICK();
    void* value = tsc_gc_try_malloc_traced(size);
    if (!value) tsc_panic("out of memory allocating traced storage");
    return value;
}
#else
int tsc_gc_boxed_storage_kind(void) { return -1; }
void* tsc_gc_malloc_traced(size_t size) { return TSC_GC_MALLOC(size); }
#endif

void* tsc_agent_storage(const void* key,size_t size) {
    if (!key || !size) tsc_panic("agent storage requires a canonical declaration");
    tsc_agent_t* owner = tsc_agent_current()->identity_owner;
    pthread_mutex_lock(&g_agent_mutex);
    for (tsc_agent_storage_entry_t* entry=owner->storage;entry;entry=entry->next) {
        if (entry->key != key) continue;
        if (entry->size != size) {pthread_mutex_unlock(&g_agent_mutex);tsc_panic("agent storage requires a canonical declaration");}
        void* value=entry->value;pthread_mutex_unlock(&g_agent_mutex);return value;
    }
    tsc_agent_storage_entry_t* entry=TSC_GC_MALLOC(sizeof(*entry));
    void* value=tsc_gc_malloc_traced(size);memset(value,0,size);
    *entry=(tsc_agent_storage_entry_t){.key=key,.size=size,.value=value,.next=owner->storage};
    owner->storage=entry;pthread_mutex_unlock(&g_agent_mutex);return value;
}
uint64_t tsc_agent_next_module_async_evaluation_order(void) {
    tsc_agent_t* agent = tsc_agent_current();
    if (agent->module_async_evaluation_count == UINT64_MAX)
        tsc_panic("module async evaluation order exhausted");
    return agent->module_async_evaluation_count++;
}
void tsc_agent_hold(tsc_agent_t* agent,bool value){__atomic_store_n(&agent->held,value,__ATOMIC_SEQ_CST);tsc_runtime_wake_event_loop();}
static bool agent_held(void){return __atomic_load_n(&tsc_agent_current()->held,__ATOMIC_SEQ_CST);}
tsc_environment_t** tsc_agent_environment_slot(void){return &tsc_agent_current()->environment;}
struct tsc_callee_frame** tsc_agent_callee_slot(void){return &tsc_agent_current()->callee;}
bool tsc_atomics_can_block(void){return tsc_agent_current()->can_block;}
void tsc_atomics_set_can_block(bool value){tsc_agent_current()->can_block=value;}
void tsc_agent_release(tsc_agent_t* agent){
    if(!agent||agent->retired||agent==g_current_agent||agent==g_main_agent)tsc_panic("Cannot release an active runtime agent");
    tsc_atomics_abandon_agent(agent);
    pthread_mutex_lock(&g_agent_mutex);tsc_agent_t** link=&g_agents;
    while(*link&&*link!=agent)link=&(*link)->next;
    if(*link)*link=agent->next;
    /* A retired agent's program storage is unreachable by contract; clearing
     * it releases its globals even if a stale word still reaches the block. */
    for(tsc_agent_storage_entry_t* entry=agent->storage;entry;entry=entry->next)if(entry->value)memset(entry->value,0,entry->size);
    memset(agent,0,sizeof(*agent));agent->retired=true;pthread_mutex_unlock(&g_agent_mutex);
}
#define g_current_realm (tsc_agent_current()->realm)
#define g_current_parse_unit (tsc_agent_current()->parse_unit)
#define g_try_top (tsc_agent_current()->try_top)
#define g_call_activation_top (tsc_agent_current()->activation_top)
#define g_current_throw (tsc_agent_current()->current_throw)
#define g_next_tick_queue (tsc_agent_current()->next_tick_queue)
#define g_next_tick_len (tsc_agent_current()->next_tick_len)
#define g_next_tick_cap (tsc_agent_current()->next_tick_cap)
#define g_microtask_queue (tsc_agent_current()->microtask_queue)
#define g_microtask_len (tsc_agent_current()->microtask_len)
#define g_microtask_cap (tsc_agent_current()->microtask_cap)
#define g_immediate_queue (tsc_agent_current()->immediate_queue)
#define g_immediate_len (tsc_agent_current()->immediate_len)
#define g_immediate_cap (tsc_agent_current()->immediate_cap)
#define g_timeout_queue (tsc_agent_current()->timeout_queue)
#define g_timeout_len (tsc_agent_current()->timeout_len)
#define g_timeout_cap (tsc_agent_current()->timeout_cap)
#define g_next_timer_id (tsc_agent_current()->next_timer_id)
#define g_timer_now (tsc_agent_current()->timer_now)
#define g_timer_now_set (tsc_agent_current()->timer_now_set)



/* Each agent owns one canonical callable-identity registry. Keys stay immutable
 * after publication; ordinary property mutation does not change identity. */
#define g_function_identity_entries (tsc_agent_current()->identity_owner->function_identity_entries)
#define g_function_identity_count (tsc_agent_current()->identity_owner->function_identity_count)
#define g_function_identity_capacity (tsc_agent_current()->identity_owner->function_identity_capacity)
#define g_function_identity_strong (tsc_agent_current()->identity_owner->function_identity_strong)

static uint64_t function_identity_hash(const tsc_function_identity_key_t* key) {
    const uint64_t words[] = { (uint64_t)key->kind, (uintptr_t)key->realm,
        (uintptr_t)key->parse_unit, (uintptr_t)key->lexical_environment, key->code,
        (uintptr_t)key->construct, (uintptr_t)key->env,
        (uintptr_t)key->listener_identity, key->listener_order };
    uint64_t hash = UINT64_C(0x9e3779b97f4a7c15);
    for (size_t index = 0; index < sizeof(words) / sizeof(words[0]); ++index) {
        uint64_t word = words[index];
        word = (word ^ (word >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
        word = (word ^ (word >> 27)) * UINT64_C(0x94d049bb133111eb);
        hash ^= word ^ (word >> 31);
        hash = (hash << 27 | hash >> 37) * UINT64_C(0x9e3779b97f4a7c15);
    }
    return hash;
}

static bool function_identity_key_equal(const tsc_function_identity_key_t* left,
    const tsc_function_identity_key_t* right) {
    return left->kind == right->kind && left->realm == right->realm &&
        left->parse_unit == right->parse_unit && left->lexical_environment == right->lexical_environment &&
        left->code == right->code && left->construct == right->construct &&
        left->env == right->env && left->listener_identity == right->listener_identity &&
        left->listener_order == right->listener_order;
}

static size_t function_identity_slot(tsc_function_identity_entry_t* entries,
    size_t capacity, const tsc_function_identity_key_t* key) {
    size_t index = (size_t)function_identity_hash(key) & (capacity - 1);
    while (entries[index].occupied && !function_identity_key_equal(&entries[index].key, key)) {
        index = (index + 1) & (capacity - 1);
    }
    return index;
}

/* Environment-free identities (built-ins, top-level functions) are bounded by
 * code x realm and stay strongly held, because runtime caches may reference
 * them only through NaN-boxed words. Closure identities carry an environment
 * and are unbounded, so the table holds them weakly: it lives in pointer-free
 * memory and, at the end of each mark phase, entries whose identity was not
 * marked are cleared before the sweep can free it. */
static void function_identity_link(tsc_function_identity_entry_t* entry, tsc_function_identity_t** strong, tsc_function_identity_t* identity) {
    entry->identity = identity;
    if (!entry->key.env) *strong = identity;
#ifdef TSC_NO_GC
    else *strong = identity;
#endif
}

#ifndef TSC_NO_GC
typedef struct function_identity_table { tsc_agent_t* owner; struct function_identity_table* next; } function_identity_table_t;
static function_identity_table_t* function_identity_tables;
static GC_on_collection_event_proc function_identity_previous_event;
static pthread_once_t function_identity_event_once = PTHREAD_ONCE_INIT;

/* Runs at GC_EVENT_MARK_END with the world stopped: from the weak collector
 * after its ephemeron pass, or from the handler below when that collector is
 * not installed, so every reachable identity is already marked. */
void tsc_function_identity_mark_end(void) {
    for (function_identity_table_t* table = function_identity_tables; table; table = table->next) {
        tsc_agent_t* owner = table->owner;
        tsc_function_identity_entry_t* entries = owner->function_identity_entries;
        for (size_t index = 0; entries && index < owner->function_identity_capacity; ++index) {
            tsc_function_identity_entry_t* entry = &entries[index];
            if (!entry->identity || !entry->key.env) continue;
            void* base = GC_base(entry->identity);
            if (!base || !GC_is_marked(base)) entry->identity = NULL;
        }
    }
}
static void function_identity_event(GC_EventType stage) {
    if (function_identity_previous_event) function_identity_previous_event(stage);
    if (stage == GC_EVENT_MARK_END && !tsc_weak_collector_installed) tsc_function_identity_mark_end();
}
static void function_identity_event_install(void) {
    function_identity_previous_event = GC_get_on_collection_event();
    GC_set_on_collection_event(function_identity_event);
}
static void* function_identity_table_add_locked(void* data) {
    function_identity_table_t* table = data;
    table->next = function_identity_tables;
    function_identity_tables = table;
    return NULL;
}
#endif

typedef struct {
    tsc_agent_t* owner;
    tsc_function_identity_entry_t* entries;
    tsc_function_identity_t** strong;
    size_t capacity;
} function_identity_rebuild_t;

/* Copies live entries and installs the new table without allocating, under
 * the allocation lock, so no collection observes a half-built table. */
static void* function_identity_rebuild_locked(void* data) {
    function_identity_rebuild_t* plan = data;
    tsc_agent_t* owner = plan->owner;
    size_t count = 0;
    for (size_t index = 0; index < owner->function_identity_capacity; ++index) {
        tsc_function_identity_entry_t* old = &owner->function_identity_entries[index];
        if (!old->identity) continue;
        size_t at = function_identity_slot(plan->entries, plan->capacity, &old->key);
        plan->entries[at].key = old->key;
        plan->entries[at].occupied = true;
        function_identity_link(&plan->entries[at], &plan->strong[at], old->identity);
        ++count;
    }
#ifdef TSC_NO_GC
    free(owner->function_identity_entries);
    free(owner->function_identity_strong);
#endif
    owner->function_identity_entries = plan->entries;
    owner->function_identity_strong = plan->strong;
    owner->function_identity_capacity = plan->capacity;
    owner->function_identity_count = count;
    return NULL;
}

/* Rebuilds the table from its live entries, sized for `extra` more. Dead
 * entries (identity cleared at mark end) are dropped here. */
static void function_identity_rebuild(size_t extra) {
    tsc_agent_t* owner = tsc_agent_current()->identity_owner;
    size_t live = 0;
    for (size_t index = 0; index < owner->function_identity_capacity; ++index)
        if (owner->function_identity_entries[index].identity) ++live;
    if (live > SIZE_MAX / 4 - extra) tsc_panic("function identity registry capacity overflow");
    size_t capacity = 16;
    while (capacity < (live + extra) * 4) {
        if (capacity > SIZE_MAX / 2 / sizeof(tsc_function_identity_entry_t))
            tsc_panic("function identity registry capacity overflow");
        capacity *= 2;
    }
#ifndef TSC_NO_GC
    if (!owner->function_identity_entries) {
        (void)pthread_once(&function_identity_event_once, function_identity_event_install);
        function_identity_table_t* table = TSC_GC_MALLOC(sizeof(*table));
        table->owner = owner;
        (void)GC_call_with_alloc_lock(function_identity_table_add_locked, table);
    }
#endif
    function_identity_rebuild_t plan = { owner, NULL, NULL, capacity };
    plan.entries = TSC_GC_MALLOC_ATOMIC(tsc_alloc_size((size_t)(capacity), sizeof(*plan.entries)));
    memset(plan.entries, 0, capacity * sizeof(*plan.entries));
    plan.strong = TSC_GC_MALLOC(tsc_alloc_size((size_t)(capacity), sizeof(*plan.strong)));
    memset(plan.strong, 0, capacity * sizeof(*plan.strong));
#ifndef TSC_NO_GC
    (void)GC_call_with_alloc_lock(function_identity_rebuild_locked, &plan);
#else
    (void)function_identity_rebuild_locked(&plan);
#endif
}

tsc_function_identity_t* tsc_function_identity_lookup(const tsc_function_identity_key_t* key) {
    tsc_runtime_lock();
    tsc_function_identity_t* identity = g_function_identity_capacity
        ? g_function_identity_entries[function_identity_slot(g_function_identity_entries,
            g_function_identity_capacity, key)].identity : NULL;
    tsc_runtime_unlock();
    return identity;
}

tsc_function_identity_t* tsc_function_identity_register(tsc_function_identity_t* identity) {
    tsc_function_identity_key_t key = { .kind = identity->kind, .realm = identity->realm,
        .parse_unit = identity->parse_unit, .lexical_environment = identity->lexical_environment,
        .construct = identity->construct, .env = identity->env };
    switch (identity->kind) {
        case TSC_FUNCTION_IDENTITY_GETTER: key.code = (uintptr_t)identity->code.getter; break;
        case TSC_FUNCTION_IDENTITY_SETTER: key.code = (uintptr_t)identity->code.setter; break;
        case TSC_FUNCTION_IDENTITY_EVENT_LISTENER:
            key.code = (uintptr_t)identity->code.event_listener.fn;
            key.listener_identity = identity->code.event_listener.identity;
            break;
        case TSC_FUNCTION_IDENTITY_EVENT_RAW_LISTENER:
            key.code = (uintptr_t)identity->code.event_raw_identity.fn;
            key.listener_identity = identity->code.event_raw_identity.identity;
            key.listener_order = identity->code.event_raw_identity.order;
            break;
        default: key.code = (uintptr_t)identity->code.generic; break;
    }
    tsc_runtime_lock();
    if (!g_function_identity_capacity || g_function_identity_count >= g_function_identity_capacity / 2)
        function_identity_rebuild(1);
    size_t at = function_identity_slot(g_function_identity_entries, g_function_identity_capacity, &key);
    tsc_function_identity_entry_t* entry = &g_function_identity_entries[at];
    if (!entry->occupied) {
        entry->key = key;
        entry->occupied = true;
        ++g_function_identity_count;
    }
    tsc_function_identity_t* volatile existing = entry->identity;
    if (existing) identity = existing;
    else function_identity_link(entry, &g_function_identity_strong[at], identity);
    tsc_runtime_unlock();
    return identity;
}


/* A parse unit is one evaluation of one Script, Module or eval code. For a
 * member of an eval source family (src/eval-source-family.ts) it also holds
 * the member's code units at the family's holes: the class's compiled code
 * reads them wherever the member's text differs from the representative's
 * (a RegularExpressionLiteral pattern), and functions the eval code creates
 * keep the parse unit, so they read the same units later. */
struct tsc_parse_unit {
    unsigned char identity;
    uint16_t* family_units;
    size_t family_unit_count;
};

tsc_parse_unit_t* tsc_parse_unit_new(void) {
    return (tsc_parse_unit_t*)TSC_GC_MALLOC(sizeof(tsc_parse_unit_t));
}

tsc_parse_unit_t* tsc_parse_unit_current(void) { return g_current_parse_unit; }

tsc_parse_unit_t* tsc_parse_unit_swap(tsc_parse_unit_t* unit) {
    tsc_parse_unit_t* previous = g_current_parse_unit;
    g_current_parse_unit = unit;
    return previous;
}

bool tsc_eval_family_member(const tsc_str_t* source, const int32_t* pattern, size_t length,
                            const uint32_t* domains, uint16_t* units, uint32_t* member) {
    size_t source_length = 0;
    const uint16_t* code_units = tsc_str_utf16_units(source, &source_length);
    if (source_length != length) return false;
    size_t holes = 0;
    for (size_t index = 0; index < length; index++) {
        if (pattern[index] < 0) units[holes++] = code_units[index];
        else if (code_units[index] != (uint16_t)pattern[index]) return false;
    }
    uint32_t index_value = 0;
    const uint32_t* domain = domains;
    for (size_t hole = 0; hole < holes; hole++) {
        uint32_t pairs = *domain++, rank = 0, size = 0;
        bool found = false;
        for (uint32_t pair = 0; pair < pairs; pair++) {
            uint32_t low = domain[2 * pair], high = domain[2 * pair + 1];
            if (!found && units[hole] >= low && units[hole] <= high) { rank = size + (units[hole] - low); found = true; }
            size += high - low + 1;
        }
        domain += 2 * pairs;
        if (!found) return false;
        index_value = index_value * size + rank;
    }
    *member = index_value;
    return true;
}

int64_t tsc_eval_family_class(uint32_t member, const uint32_t* classes, size_t rows) {
    size_t low = 0, high = rows;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        const uint32_t* row = classes + 3 * middle;
        if (member < row[0]) high = middle;
        else if (member > row[1]) low = middle + 1;
        else return (int64_t)row[2];
    }
    return -1;
}

void tsc_eval_family_enter(const uint16_t* units, size_t count) {
    tsc_parse_unit_t* unit = g_current_parse_unit;
    if (!unit) tsc_panic("eval source family evaluated outside a parse unit");
    uint16_t* copy = (uint16_t*)TSC_GC_MALLOC_ATOMIC(tsc_alloc_size(count ? count : 1, sizeof(uint16_t)));
    memcpy(copy, units, count * sizeof(uint16_t));
    unit->family_units = copy;
    unit->family_unit_count = count;
}

tsc_str_t* tsc_eval_family_text(const int32_t* pieces, size_t count) {
    tsc_parse_unit_t* unit = g_current_parse_unit;
    uint16_t* text = (uint16_t*)TSC_GC_MALLOC_ATOMIC(tsc_alloc_size(count ? count : 1, sizeof(uint16_t)));
    for (size_t index = 0; index < count; index++) {
        if (pieces[index] >= 0) { text[index] = (uint16_t)pieces[index]; continue; }
        size_t hole = (size_t)(-pieces[index] - 1);
        if (!unit || hole >= unit->family_unit_count) tsc_panic("eval source family hole read outside its evaluation");
        text[index] = unit->family_units[hole];
    }
    return tsc_str_from_units_range(text, 0, count);
}

tsc_realm_t* tsc_realm_new(void) {
    return (tsc_realm_t*)TSC_GC_MALLOC(sizeof(tsc_realm_t));
}

tsc_realm_t* tsc_realm_current(void) {
    if (g_current_realm) return g_current_realm;
    tsc_agent_t* agent=tsc_agent_current();
    if(!agent->owns_jobs&&agent!=g_main_agent){
        tsc_runtime_lock();
        if(!g_main_agent->realm)g_main_agent->realm=tsc_realm_new();
        agent->realm=g_main_agent->realm;tsc_runtime_unlock();return agent->realm;
    }
    tsc_realm_t* realm = tsc_realm_new();
    g_current_realm = realm;
    return realm;
}

tsc_realm_t* tsc_realm_swap(tsc_realm_t* realm) {
    if (!realm) tsc_panic("cannot enter a null Realm");
    tsc_realm_t* previous = tsc_realm_current();
    g_current_realm = realm;
    return previous;
}

void* tsc_realm_state_get(const void* key) {
    if (!key) return NULL;
    for (tsc_realm_state_entry_t* entry = tsc_realm_current()->states;
         entry;
         entry = entry->next) {
        if (entry->key == key) return entry->value;
    }
    return NULL;
}

void tsc_realm_state_set(const void* key, void* value) {
    if (!key) tsc_panic("Realm state key is null");
    tsc_realm_t* realm = tsc_realm_current();
    for (tsc_realm_state_entry_t* entry = realm->states; entry; entry = entry->next) {
        if (entry->key != key) continue;
        entry->value = value;
        return;
    }
    tsc_realm_state_entry_t* entry =
        (tsc_realm_state_entry_t*)TSC_GC_MALLOC(sizeof(tsc_realm_state_entry_t));
    entry->key = key;
    entry->value = value;
    entry->next = realm->states;
    realm->states = entry;
}

tsc_value_t tsc_value_array(tsc_array_t* a) { return value_box(TSC_VALUE_TAG_ARRAY, (uintptr_t)a); }
tsc_value_t tsc_value_object(tsc_object_t* o) { return value_box(TSC_VALUE_TAG_OBJECT, (uintptr_t)o); }

void tsc_function_init_metadata(tsc_function_identity_t* entry, double length, tsc_str_t* name) {
    if (!entry) return;
    if (!name) name = tsc_str_from_lit("", 0);
    entry->is_html_dda = false;
    entry->has_prototype_property =
        entry->kind == TSC_FUNCTION_IDENTITY_GENERIC || entry->construct != NULL;
    entry->construct_allocates_receiver = entry->has_prototype_property;
    entry->length = length;
    entry->name = name;
    entry->source_text = NULL;
    entry->props = tsc_object_new();
    tsc_object_define(entry->props, tsc_str_from_lit("length", 6), tsc_value_num(length), false, false, true);
    tsc_object_define(entry->props, tsc_str_from_lit("name", 4), tsc_value_string(name), false, false, true);
}

void tsc_function_identity_set_prototype(tsc_function_identity_t* entry, tsc_value_t prototype) {
    if (!entry) return;
    entry->prototype = prototype;
    entry->prototype_gc_root = tsc_value_gc_root(prototype);
}

void tsc_function_identity_set_own_prototype(tsc_function_identity_t* entry, tsc_value_t prototype) {
    if (!entry) return;
    entry->func_prototype = prototype;
    entry->func_prototype_gc_root = tsc_value_gc_root(prototype);
    entry->func_prototype_initialized = true;
}

typedef struct {
    tsc_function_identity_t* prototype_identity;
    tsc_function_identity_t* constructor_identity;
    tsc_function_identity_t* throw_type_error_identity;
    /* The legacy accessor functions (caller get/set, arguments get/set)
     * every non-strict ordinary function shares as own properties. */
    tsc_value_t legacy_accessors[4];
    int initialization_state;
} tsc_function_intrinsics_t;

static const char function_intrinsics_realm_state_key = 0;

static tsc_function_intrinsics_t* function_intrinsics_for_current_realm(void) {
    tsc_function_intrinsics_t* intrinsics =
        (tsc_function_intrinsics_t*)tsc_realm_state_get(
            &function_intrinsics_realm_state_key
        );
    if (intrinsics) return intrinsics;
    tsc_runtime_lock();
    intrinsics = (tsc_function_intrinsics_t*)tsc_realm_state_get(
        &function_intrinsics_realm_state_key
    );
    if (!intrinsics) {
        intrinsics = (tsc_function_intrinsics_t*)TSC_GC_MALLOC(
            sizeof(tsc_function_intrinsics_t)
        );
        memset(intrinsics, 0, sizeof(*intrinsics));
        tsc_realm_state_set(&function_intrinsics_realm_state_key, intrinsics);
    }
    tsc_runtime_unlock();
    return intrinsics;
}

static tsc_value_t function_prototype_call_body(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    (void)this_arg;
    (void)args;
    return tsc_value_undefined();
}

static tsc_function_source_callback_t function_source_callback;

typedef struct {
    tsc_dynamic_function_kind_t kind;
    const char* name;
    const char* source_prefix;
    tsc_intrinsic_default_prototype_kind_t default_prototype;
    bool generator;
    bool asynchronous;
} dynamic_function_descriptor_t;
static const dynamic_function_descriptor_t dynamic_function_descriptors[] = {
    { TSC_DYNAMIC_FUNCTION_ORDINARY, "Function", "function", TSC_INTRINSIC_DEFAULT_FUNCTION_PROTOTYPE, false, false },
    { TSC_DYNAMIC_FUNCTION_GENERATOR, "GeneratorFunction", "function*", TSC_INTRINSIC_DEFAULT_GENERATOR_FUNCTION_PROTOTYPE, true, false },
    { TSC_DYNAMIC_FUNCTION_ASYNC, "AsyncFunction", "async function", TSC_INTRINSIC_DEFAULT_ASYNC_FUNCTION_PROTOTYPE, false, true },
    { TSC_DYNAMIC_FUNCTION_ASYNC_GENERATOR, "AsyncGeneratorFunction", "async function*", TSC_INTRINSIC_DEFAULT_ASYNC_GENERATOR_FUNCTION_PROTOTYPE, true, true },
};
static const dynamic_function_descriptor_t* dynamic_function_descriptor(tsc_dynamic_function_kind_t kind) {
    for (size_t index = 0; index < sizeof(dynamic_function_descriptors) / sizeof(*dynamic_function_descriptors); ++index)
        if (dynamic_function_descriptors[index].kind == kind) return &dynamic_function_descriptors[index];
    tsc_panic("unknown dynamic function kind");
}

void tsc_function_set_source_callback(tsc_function_source_callback_t callback) {
    function_source_callback = callback;
}

tsc_value_t tsc_function_create_from_source(tsc_dynamic_function_kind_t kind, tsc_value_t (*factory)(void), tsc_str_t* parameters, tsc_str_t* body) {
    const dynamic_function_descriptor_t* descriptor = dynamic_function_descriptor(kind);
    tsc_value_t new_target = tsc_value_current_new_target();
    if (tsc_value_is_undefined(new_target)) new_target = tsc_value_current_callee();
    tsc_value_t prototype = tsc_value_get_prototype_from_constructor(
        new_target, descriptor->default_prototype
    );
    void* volatile prototype_root = tsc_value_gc_root(prototype);
    tsc_parse_unit_t* volatile unit = tsc_parse_unit_new();
    tsc_parse_unit_t* previous_unit = tsc_parse_unit_swap(unit);
    tsc_environment_t* previous_environment = tsc_environment_swap(NULL);
    tsc_value_t result = tsc_dynamic_function_value(factory(), kind);
    (void)tsc_environment_swap(previous_environment);
    (void)tsc_parse_unit_swap(previous_unit);
    (void)unit;
    tsc_function_identity_t* identity = (tsc_function_identity_t*)value_ptr(result);
    tsc_function_identity_set_prototype(identity, prototype);
    identity->name = tsc_str_from_lit("anonymous", 9);
    tsc_object_define(identity->props, tsc_str_from_lit("name", 4),
        tsc_value_string(identity->name), false, false, true);
    tsc_array_t* source_parts = tsc_array_new(sizeof(tsc_str_t*), 5);
    tsc_str_t* prefix = tsc_str_concat(tsc_str_from_cstr(descriptor->source_prefix), tsc_str_from_lit(" anonymous(", 11));
    tsc_str_t* middle = tsc_str_from_lit("\n) {\n", 5);
    tsc_str_t* suffix = tsc_str_from_lit("\n}", 2);
    tsc_array_push_raw(source_parts, &prefix);
    tsc_array_push_raw(source_parts, &parameters);
    tsc_array_push_raw(source_parts, &middle);
    tsc_array_push_raw(source_parts, &body);
    tsc_array_push_raw(source_parts, &suffix);
    identity->source_text = tsc_str_concat_parts(source_parts);
    (void)prototype_root;
    return result;
}

static tsc_value_t function_constructor_body(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    const dynamic_function_descriptor_t* descriptor = env ? env : dynamic_function_descriptor(TSC_DYNAMIC_FUNCTION_ORDINARY);
    const size_t count = args ? args->len : 0;
    /* Actual argument values have already been evaluated by the call boundary.
     * Convert each parameter and then the body in source order. Decoded string
     * pointers stay visible to the conservative collector across later calls. */
    tsc_array_t* volatile strings = tsc_array_new(sizeof(tsc_str_t*), count ? count : 1);
    for (size_t index = 0; index < count; index++) {
        tsc_str_t* volatile string = tsc_value_to_string(TSC_ARR(tsc_value_t, args, index));
        tsc_array_push_raw(strings, (const void*)&string);
    }
    tsc_str_t* volatile parameters = tsc_str_from_lit("", 0);
    if (count > 1) {
        tsc_array_t* parts = tsc_array_new(sizeof(tsc_str_t*), count);
        tsc_str_t* comma = tsc_str_from_lit(",", 1);
        for (size_t index = 0; index + 1 < count; index++) {
            if (index) tsc_array_push_raw(parts, &comma);
            tsc_str_t* string = TSC_ARR(tsc_str_t*, strings, index);
            tsc_array_push_raw(parts, &string);
        }
        parameters = tsc_str_concat_parts(parts);
    }
    tsc_str_t* volatile body = count ? TSC_ARR(tsc_str_t*, strings, count - 1) : tsc_str_from_lit("", 0);
    tsc_value_t result = function_source_callback
        ? function_source_callback(descriptor->kind, parameters, body) : tsc_value_undefined();
    if (!tsc_value_is_undefined(result)) {
        return result;
    }
#ifdef TSC_UNSAFE_EVAL
    return tsc_node_function_source(descriptor->kind, parameters, body);
#else
    (void)args;
    tsc_throw_error(
        TSC_ERROR_EVAL,
        tsc_str_from_cstr("Function source is outside the finite AOT graph")
    );
    return tsc_value_undefined();
#endif
}

static tsc_array_t* function_argument_tail(tsc_array_t* args, size_t start) {
    const size_t length = args && args->len > start ? args->len - start : 0;
    tsc_array_t* tail = tsc_array_new(sizeof(tsc_value_t), length ? length : 1);
    for (size_t i = 0; i < length; i++) {
        tsc_array_push_value(tail, TSC_ARR(tsc_value_t, args, start + i));
    }
    return tail;
}

static void function_prototype_require_callable(tsc_value_t value, const char* method) {
    if (tsc_value_is_callable(value)) return;
    tsc_str_t* prefix = tsc_str_from_lit("Function.prototype.", 19);
    tsc_str_t* name = tsc_str_from_cstr(method);
    tsc_throw_error(
        TSC_ERROR_TYPE,
        tsc_str_concat(tsc_str_concat(prefix, name), tsc_str_from_lit(" called on non-callable value", 29))
    );
}

static tsc_value_t function_prototype_call(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    function_prototype_require_callable(this_arg, "call");
    tsc_value_t receiver = args && args->len > 0
        ? TSC_ARR(tsc_value_t, args, 0)
        : tsc_value_undefined();
    return tsc_value_tail_call(
        this_arg,
        receiver,
        tsc_value_array(function_argument_tail(args, 1))
    );
}

static tsc_value_t function_prototype_apply(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    function_prototype_require_callable(this_arg, "apply");
    tsc_value_t receiver = args && args->len > 0
        ? TSC_ARR(tsc_value_t, args, 0)
        : tsc_value_undefined();
    tsc_value_t argument_list = args && args->len > 1
        ? TSC_ARR(tsc_value_t, args, 1)
        : tsc_value_undefined();
    if (tsc_value_is_nullish(argument_list)) {
        argument_list = tsc_value_array(tsc_array_new(sizeof(tsc_value_t), 1));
    }
    return tsc_value_tail_call(this_arg, receiver, argument_list);
}

static tsc_value_t function_prototype_bind(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    function_prototype_require_callable(this_arg, "bind");
    tsc_value_t receiver = args && args->len > 0
        ? TSC_ARR(tsc_value_t, args, 0)
        : tsc_value_undefined();
    return tsc_value_bind_function(this_arg, receiver, function_argument_tail(args, 1));
}

static tsc_value_t function_prototype_to_string(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    (void)args;
    function_prototype_require_callable(this_arg, "toString");
    tsc_str_t* name = tsc_str_from_lit("", 0);
    if (value_is_box(this_arg) && value_tag(this_arg) == TSC_VALUE_TAG_FUNCTION) {
        tsc_function_identity_t* identity = (tsc_function_identity_t*)value_ptr(this_arg);
        if (identity->source_text) return tsc_value_string(identity->source_text);
        /* InitialName is internal metadata. Mutable name properties and Proxy
         * traps are never consulted by Function.prototype.toString. Other
         * callables use the permitted anonymous NativeFunction form. */
        if (identity->kind == TSC_FUNCTION_IDENTITY_BUILTIN && identity->name) name = identity->name;
    }
    tsc_str_t* source = tsc_str_concat(tsc_str_from_lit("function ", 9), name);
    source = tsc_str_concat(source, tsc_str_from_lit("() { [native code] }", 20));
    return tsc_value_string(source);
}

static tsc_value_t throw_type_error_body(void* env, tsc_value_t receiver, tsc_array_t* args) {
    (void)env; (void)receiver; (void)args;
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("restricted function property"));
    return tsc_value_undefined();
}

static tsc_object_t* arguments_object_new(tsc_array_t* arguments, tsc_array_t* parameter_cells,
        tsc_value_t callee, bool restricted_callee);

/* The legacy `caller` and `arguments` extension. Function.prototype keeps
 * the spec's %ThrowTypeError% accessors (AddRestrictedFunctionProperties);
 * each non-strict ordinary function carries its own configurable,
 * non-enumerable `caller` and `arguments` accessors instead, which
 * sec-forbidden-extensions permits for exactly those functions (Node exposes
 * the same reads through Function.prototype). The shared getters still throw
 * a TypeError for any other receiver. caller is the non-strict normal function whose value-call frame
 * sits directly below the receiver's most recent frame (call, apply,
 * Reflect.apply and bound functions are transparent; a built-in or strict
 * caller reads as null); a call that did not pass through a value-call
 * frame also reads as null, a permitted implementation-defined value.
 * arguments is a fresh unmapped snapshot of the receiver's most recent
 * active argument list, or null when the receiver is not executing. */
static void legacy_accessor_require(tsc_value_t receiver) {
    if (value_is_box(receiver) && value_tag(receiver) == TSC_VALUE_TAG_FUNCTION &&
        ((const tsc_function_identity_t*)value_ptr(receiver))->legacy_caller_receiver) return;
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr(
        "'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them"));
}
static tsc_value_t function_caller_getter(void* env, tsc_value_t receiver, tsc_array_t* args) {
    (void)env; (void)args;
    legacy_accessor_require(receiver);
    return tsc_function_legacy_caller(receiver);
}
static tsc_value_t function_caller_setter(void* env, tsc_value_t receiver, tsc_array_t* args) {
    (void)env; (void)args;
    legacy_accessor_require(receiver);
    return tsc_value_undefined();
}
static tsc_value_t function_arguments_getter(void* env, tsc_value_t receiver, tsc_array_t* args) {
    (void)env; (void)args;
    legacy_accessor_require(receiver);
    const void* identity = value_ptr(receiver);
    for (tsc_call_activation_t* activation = g_call_activation_top; activation; activation = activation->prev) {
        if (!value_is_box(activation->callee) || value_tag(activation->callee) != TSC_VALUE_TAG_FUNCTION ||
            value_ptr(activation->callee) != identity) continue;
        return tsc_value_object(arguments_object_new(activation->arguments, NULL, activation->callee, false));
    }
    return tsc_value_null();
}
static tsc_value_t function_arguments_setter(void* env, tsc_value_t receiver, tsc_array_t* args) {
    (void)env; (void)args;
    legacy_accessor_require(receiver);
    return tsc_value_undefined();
}
static void define_legacy_accessor(tsc_value_t target, tsc_str_t* key, tsc_value_t getter, tsc_value_t setter) {
    tsc_descriptor_record_t descriptor = { .present = TSC_DESCRIPTOR_BIT(GET) |
        TSC_DESCRIPTOR_BIT(SET) | TSC_DESCRIPTOR_BIT(ENUMERABLE) | TSC_DESCRIPTOR_BIT(CONFIGURABLE) };
    descriptor.values[TSC_DESCRIPTOR_GET] = getter;
    descriptor.values[TSC_DESCRIPTOR_SET] = setter;
    descriptor.values[TSC_DESCRIPTOR_ENUMERABLE] = tsc_value_bool(false);
    descriptor.values[TSC_DESCRIPTOR_CONFIGURABLE] = tsc_value_bool(true);
    if (!tsc_value_define_property_record(target, key, &descriptor))
        tsc_panic("legacy function accessor definition failed");
}

/* Every restricted accessor retains the same actual Realm intrinsic. */
static void define_restricted_accessor(tsc_value_t target, tsc_str_t* name,
        tsc_value_t thrower, bool configurable) {
    tsc_descriptor_record_t descriptor = { .present = TSC_DESCRIPTOR_BIT(GET) |
        TSC_DESCRIPTOR_BIT(SET) | TSC_DESCRIPTOR_BIT(ENUMERABLE) | TSC_DESCRIPTOR_BIT(CONFIGURABLE) };
    descriptor.values[TSC_DESCRIPTOR_GET] = thrower;
    descriptor.values[TSC_DESCRIPTOR_SET] = thrower;
    descriptor.values[TSC_DESCRIPTOR_ENUMERABLE] = tsc_value_bool(false);
    descriptor.values[TSC_DESCRIPTOR_CONFIGURABLE] = tsc_value_bool(configurable);
    if (!tsc_value_define_property_record(target, name, &descriptor))
        tsc_panic("restricted accessor definition failed");
}

static tsc_value_t function_prototype_has_instance(void* env,tsc_value_t receiver,tsc_array_t* args) {
    (void)env;
    return tsc_value_bool(tsc_value_ordinary_has_instance(receiver,args&&args->len?TSC_ARR(tsc_value_t,args,0):tsc_value_undefined()));
}
bool tsc_function_is_intrinsic_has_instance(tsc_value_t method) {
    if(!value_is_box(method)||value_tag(method)!=TSC_VALUE_TAG_FUNCTION)return false;
    const tsc_function_identity_t* identity=(const tsc_function_identity_t*)value_ptr(method);
    return identity&&identity->kind==TSC_FUNCTION_IDENTITY_BUILTIN&&identity->code.generic==function_prototype_has_instance;
}

static void function_prototype_define_method(
    tsc_function_identity_t* prototype,
    const char* name,
    size_t name_len,
    double length,
    tsc_generic_function_t body
) {
    tsc_object_define(
        prototype->props,
        tsc_str_from_lit(name, name_len),
        tsc_value_function_builtin_named(body, NULL, length, tsc_str_from_lit(name, name_len)),
        true,
        false,
        true
    );
}

static tsc_function_intrinsics_t* ensure_function_intrinsics(void) {
    tsc_function_intrinsics_t* intrinsics = function_intrinsics_for_current_realm();
    if (intrinsics->initialization_state == 2) return intrinsics;
    tsc_runtime_lock();
    if (intrinsics->initialization_state == 0) {
        intrinsics->initialization_state = 1;

        intrinsics->prototype_identity = (tsc_function_identity_t*)TSC_GC_MALLOC(sizeof(tsc_function_identity_t));
        intrinsics->constructor_identity = (tsc_function_identity_t*)TSC_GC_MALLOC(sizeof(tsc_function_identity_t));
        memset(intrinsics->prototype_identity, 0, sizeof(*intrinsics->prototype_identity));
        memset(intrinsics->constructor_identity, 0, sizeof(*intrinsics->constructor_identity));

        intrinsics->prototype_identity->kind = TSC_FUNCTION_IDENTITY_BUILTIN;
        intrinsics->prototype_identity->realm = tsc_realm_current();
        intrinsics->prototype_identity->extensible = true;
        intrinsics->prototype_identity->func_prototype_writable = true;
        tsc_function_identity_set_prototype(intrinsics->prototype_identity, tsc_value_null());
        tsc_function_identity_set_own_prototype(intrinsics->prototype_identity, tsc_value_undefined());
        intrinsics->prototype_identity->code.generic = function_prototype_call_body;

        intrinsics->constructor_identity->kind = TSC_FUNCTION_IDENTITY_BUILTIN;
        intrinsics->constructor_identity->realm = tsc_realm_current();
        intrinsics->constructor_identity->construct_default_prototype =
            TSC_INTRINSIC_DEFAULT_FUNCTION_PROTOTYPE;
        intrinsics->constructor_identity->extensible = true;
        intrinsics->constructor_identity->func_prototype_writable = false;
        tsc_function_identity_set_prototype(intrinsics->constructor_identity, value_box(
            TSC_VALUE_TAG_FUNCTION,
            (uintptr_t)intrinsics->prototype_identity
        ));
        tsc_function_identity_set_own_prototype(
            intrinsics->constructor_identity,
            intrinsics->constructor_identity->prototype
        );
        intrinsics->constructor_identity->code.generic = function_constructor_body;
        intrinsics->constructor_identity->construct = function_constructor_body;

        intrinsics->prototype_identity = tsc_function_identity_register(intrinsics->prototype_identity);
        intrinsics->constructor_identity = tsc_function_identity_register(intrinsics->constructor_identity);

        tsc_function_init_metadata(
            intrinsics->prototype_identity,
            0.0,
            tsc_str_from_lit("", 0)
        );
        tsc_function_init_metadata(
            intrinsics->constructor_identity,
            1.0,
            tsc_str_from_lit("Function", 8)
        );
        intrinsics->constructor_identity->construct_allocates_receiver = false;

        tsc_function_identity_set_prototype(intrinsics->prototype_identity, tsc_value_object_prototype());
        const tsc_value_t prototype = value_box(
            TSC_VALUE_TAG_FUNCTION,
            (uintptr_t)intrinsics->prototype_identity
        );
        const tsc_value_t constructor = value_box(
            TSC_VALUE_TAG_FUNCTION,
            (uintptr_t)intrinsics->constructor_identity
        );
        tsc_object_define(
            intrinsics->prototype_identity->props,
            tsc_str_from_lit("constructor", 11),
            constructor,
            true,
            false,
            true
        );
#define TSC_FUNCTION_PROTOTYPE_METHOD(name, implementation, length) \
        function_prototype_define_method(intrinsics->prototype_identity, #name, sizeof(#name) - 1, (double)(length), implementation);
#include "tsc_function_prototype_methods.def"
#undef TSC_FUNCTION_PROTOTYPE_METHOD
        tsc_object_define(intrinsics->prototype_identity->props,tsc_symbol_property_key(tsc_symbol_has_instance()),
            tsc_value_function_builtin_named(function_prototype_has_instance,NULL,1.0,tsc_str_from_lit("[Symbol.hasInstance]",20)),false,false,false);
        intrinsics->throw_type_error_identity = (tsc_function_identity_t*)TSC_GC_MALLOC(sizeof(tsc_function_identity_t));
        memset(intrinsics->throw_type_error_identity, 0, sizeof(tsc_function_identity_t));
        tsc_function_identity_t* thrower_identity = intrinsics->throw_type_error_identity;
        thrower_identity->kind = TSC_FUNCTION_IDENTITY_BUILTIN;
        thrower_identity->realm = tsc_realm_current();
        thrower_identity->code.generic = throw_type_error_body;
        tsc_function_identity_set_prototype(thrower_identity, prototype);
        tsc_function_identity_set_own_prototype(thrower_identity, tsc_value_undefined());
        tsc_function_init_metadata(thrower_identity, 0.0, tsc_str_from_lit("", 0));
        tsc_object_define(thrower_identity->props, tsc_str_from_lit("length", 6), tsc_value_num(0), false, false, false);
        tsc_object_define(thrower_identity->props, tsc_str_from_lit("name", 4), tsc_value_string(tsc_str_from_lit("", 0)), false, false, false);
        tsc_object_prevent_extensions(thrower_identity->props);
        thrower_identity->extensible = false;
        tsc_value_t thrower = value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)thrower_identity);
        /* AddRestrictedFunctionProperties(%Function.prototype%). */
        size_t legacy = 0;
#define TSC_FUNCTION_RESTRICTED_PROPERTY(name) \
        define_restricted_accessor(prototype, tsc_str_from_lit(#name, sizeof(#name) - 1), thrower, true); \
        intrinsics->legacy_accessors[legacy++] = tsc_value_function_builtin_named(function_##name##_getter, NULL, 0.0, \
            tsc_str_from_lit("get " #name, sizeof("get " #name) - 1)); \
        intrinsics->legacy_accessors[legacy++] = tsc_value_function_builtin_named(function_##name##_setter, NULL, 1.0, \
            tsc_str_from_lit("set " #name, sizeof("set " #name) - 1));
#include "tsc_function_restricted_properties.def"
#undef TSC_FUNCTION_RESTRICTED_PROPERTY

        tsc_function_identity_set_prototype(intrinsics->constructor_identity, prototype);
        tsc_function_identity_set_own_prototype(intrinsics->constructor_identity, prototype);
        intrinsics->initialization_state = 2;
    }
    tsc_runtime_unlock();
    return intrinsics;
}

/* Installs the legacy `caller` and `arguments` own accessors on a non-strict
 * ordinary function (see legacy_accessor_require). */
void tsc_function_define_legacy_properties(tsc_value_t function) {
    tsc_function_intrinsics_t* intrinsics = ensure_function_intrinsics();
    size_t legacy = 0;
#define TSC_FUNCTION_RESTRICTED_PROPERTY(name) \
    define_legacy_accessor(function, tsc_str_from_lit(#name, sizeof(#name) - 1), \
        intrinsics->legacy_accessors[legacy], intrinsics->legacy_accessors[legacy + 1]); \
    legacy += 2;
#include "tsc_function_restricted_properties.def"
#undef TSC_FUNCTION_RESTRICTED_PROPERTY
}

tsc_value_t tsc_function_default_prototype(void) {
    tsc_function_intrinsics_t* intrinsics = ensure_function_intrinsics();
    return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)intrinsics->prototype_identity);
}

tsc_value_t tsc_function_constructor_value(void) {
    tsc_function_intrinsics_t* intrinsics = ensure_function_intrinsics();
    return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)intrinsics->constructor_identity);
}

typedef struct {
    tsc_object_t* prototype;
    tsc_value_t constructor;
    void* constructor_root;
    unsigned initialization_state;
} dynamic_function_intrinsic_t;

static dynamic_function_intrinsic_t* ensure_dynamic_function_intrinsic(tsc_dynamic_function_kind_t kind) {
    const dynamic_function_descriptor_t* descriptor = dynamic_function_descriptor(kind);
    dynamic_function_intrinsic_t* state = tsc_realm_state_get(descriptor);
    if (!state) {
        state = TSC_GC_MALLOC(sizeof(*state));
        *state = (dynamic_function_intrinsic_t){ .constructor = tsc_value_undefined() };
        tsc_realm_state_set(descriptor, state);
    }
    tsc_runtime_lock();
    if (state->initialization_state == 0) {
        state->initialization_state = 1;
        // Publish the ordinary prototype before linking generator prototypes,
        // whose constructor property points back to this same object.
        state->prototype = tsc_object_new_with_prototype(tsc_function_default_prototype());
        state->constructor = tsc_value_function_named_kind(function_constructor_body, function_constructor_body,
            (void*)descriptor, 1, tsc_str_from_cstr(descriptor->name), TSC_FUNCTION_IDENTITY_BUILTIN);
        state->constructor_root = tsc_value_gc_root(state->constructor);
        tsc_function_identity_t* identity = value_ptr(state->constructor);
        tsc_function_identity_set_prototype(identity, tsc_function_constructor_value());
        tsc_function_identity_set_own_prototype(identity, tsc_value_object(state->prototype));
        identity->func_prototype_initialized = true;
        identity->func_prototype_writable = false;
        identity->construct_allocates_receiver = false;
        identity->construct_default_prototype = descriptor->default_prototype;
        tsc_object_define(state->prototype, tsc_str_from_lit("constructor", 11), state->constructor, false, false, true);
        tsc_object_define(state->prototype, tsc_symbol_property_key(tsc_symbol_to_string_tag()),
            tsc_value_string(tsc_str_from_cstr(descriptor->name)), false, false, true);
        if (descriptor->generator) tsc_object_define(state->prototype, tsc_str_from_lit("prototype", 9),
            tsc_generator_prototype_value(descriptor->asynchronous), false, false, true);
        state->initialization_state = 2;
    }
    tsc_runtime_unlock();
    return state;
}

tsc_value_t tsc_dynamic_function_prototype(tsc_dynamic_function_kind_t kind) {
    if (kind == TSC_DYNAMIC_FUNCTION_ORDINARY) return tsc_function_default_prototype();
    return tsc_value_object(ensure_dynamic_function_intrinsic(kind)->prototype);
}
tsc_value_t tsc_dynamic_function_constructor_value(tsc_dynamic_function_kind_t kind) {
    if (kind == TSC_DYNAMIC_FUNCTION_ORDINARY) return tsc_function_constructor_value();
    return ensure_dynamic_function_intrinsic(kind)->constructor;
}
tsc_value_t tsc_dynamic_function_value(tsc_value_t function, tsc_dynamic_function_kind_t kind) {
    if (kind == TSC_DYNAMIC_FUNCTION_ORDINARY || !value_is_box(function) || value_tag(function) != TSC_VALUE_TAG_FUNCTION) return function;
    tsc_function_identity_t* identity = value_ptr(function);
    if (!identity->function_kind_initialized) {
        const dynamic_function_descriptor_t* descriptor = dynamic_function_descriptor(kind);
        void* volatile function_root = tsc_value_gc_root(function);
        tsc_realm_t* previous_realm = tsc_realm_swap(identity->realm);
        tsc_function_identity_set_prototype(identity, tsc_dynamic_function_prototype(kind));
        if (descriptor->generator) {
            tsc_object_t* prototype = tsc_object_new_with_prototype(tsc_generator_prototype_value(descriptor->asynchronous));
            tsc_function_identity_set_own_prototype(identity, tsc_value_object(prototype));
            identity->func_prototype_initialized = true;
            identity->has_prototype_property = true;
        }
        identity->function_kind_initialized = true;
        (void)tsc_realm_swap(previous_realm);
        (void)function_root;
    }
    return function;
}

tsc_value_t value_event_listener_identity(tsc_event_listener_fn_t fn, void* env, void* identity) {
    if (!identity) return tsc_value_undefined();
    tsc_realm_t* realm = tsc_realm_current();
    tsc_parse_unit_t* unit = tsc_parse_unit_current();
    tsc_environment_t* environment = tsc_environment_current();
    tsc_function_identity_key_t key = { .kind = TSC_FUNCTION_IDENTITY_EVENT_LISTENER,
        .realm = realm, .parse_unit = unit, .lexical_environment = environment, .code = (uintptr_t)fn, .env = env, .listener_identity = identity };
    tsc_function_identity_t* cached = tsc_function_identity_lookup(&key);
    if (cached) return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)cached);
    tsc_function_identity_t* entry = (tsc_function_identity_t*)TSC_GC_MALLOC(sizeof(tsc_function_identity_t));
    entry->kind = TSC_FUNCTION_IDENTITY_EVENT_LISTENER;
    entry->realm = realm;
    entry->parse_unit = unit;
    entry->lexical_environment = environment;
    entry->extensible = true;
    entry->func_prototype_writable = true;
    tsc_function_identity_set_prototype(entry, tsc_function_default_prototype());
    tsc_function_identity_set_own_prototype(entry, tsc_value_undefined());
    entry->construct = NULL;
    tsc_function_init_metadata(entry, 0.0, tsc_str_from_lit("", 0));
    entry->code.event_listener.fn = fn;
    entry->code.event_listener.identity = identity;
    entry->env = env;
    entry = tsc_function_identity_register(entry);
    return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)entry);
}

tsc_value_t value_event_raw_listener_identity(tsc_event_listener_fn_t fn, void* env, void* identity, uint64_t order, bool once) {
    if (!once) return value_event_listener_identity(fn, env, identity);
    if (!identity) return tsc_value_undefined();
    tsc_realm_t* realm = tsc_realm_current();
    tsc_parse_unit_t* unit = tsc_parse_unit_current();
    tsc_environment_t* environment = tsc_environment_current();
    tsc_function_identity_key_t key = { .kind = TSC_FUNCTION_IDENTITY_EVENT_RAW_LISTENER,
        .realm = realm, .parse_unit = unit, .lexical_environment = environment, .code = (uintptr_t)fn, .env = env,
        .listener_identity = identity, .listener_order = order };
    tsc_function_identity_t* cached = tsc_function_identity_lookup(&key);
    if (cached) return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)cached);
    tsc_function_identity_t* entry = (tsc_function_identity_t*)TSC_GC_MALLOC(sizeof(tsc_function_identity_t));
    entry->kind = TSC_FUNCTION_IDENTITY_EVENT_RAW_LISTENER;
    entry->realm = realm;
    entry->parse_unit = unit;
    entry->lexical_environment = environment;
    entry->extensible = true;
    entry->func_prototype_writable = true;
    tsc_function_identity_set_prototype(entry, tsc_function_default_prototype());
    tsc_function_identity_set_own_prototype(entry, tsc_value_undefined());
    entry->construct = NULL;
    tsc_function_init_metadata(entry, 0.0, tsc_str_from_lit("", 0));
    entry->code.event_raw_identity.fn = fn;
    entry->code.event_raw_identity.identity = identity;
    entry->code.event_raw_identity.order = order;
    entry->env = env;
    entry = tsc_function_identity_register(entry);
    return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)entry);
}

int tsc_argc;
char** tsc_argv;

#ifdef TSC_NO_GC
#ifdef TSC_THREADS
#include <pthread.h>
#endif
typedef struct tsc_no_gc_chunk {
    struct tsc_no_gc_chunk* next;
    size_t cap;
    size_t used;
    _Alignas(max_align_t) unsigned char data[];
} tsc_no_gc_chunk_t;

static tsc_no_gc_chunk_t* tsc_no_gc_chunks = NULL;
#ifdef TSC_THREADS
static pthread_mutex_t tsc_no_gc_chunks_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

void* tsc_no_gc_malloc_uninit(size_t n) {
#ifdef TSC_THREADS
    pthread_mutex_lock(&tsc_no_gc_chunks_mutex);
#endif
    const size_t align = _Alignof(max_align_t);
    if (n > SIZE_MAX - sizeof(tsc_no_gc_chunk_t) - align) tsc_alloc_failure(n);
    n = (n + align - 1) & ~(align - 1);
    if (!tsc_no_gc_chunks || n > tsc_no_gc_chunks->cap - tsc_no_gc_chunks->used) {
        size_t cap = n > (1u << 20) ? n : (1u << 20);
        tsc_no_gc_chunk_t* chunk = (tsc_no_gc_chunk_t*)malloc(sizeof(tsc_no_gc_chunk_t) + cap);
        if (!chunk) tsc_panic("out of memory");
        chunk->next = tsc_no_gc_chunks;
        chunk->cap = cap;
        chunk->used = 0;
        tsc_no_gc_chunks = chunk;
    }
    void* p = tsc_no_gc_chunks->data + tsc_no_gc_chunks->used;
    tsc_no_gc_chunks->used += n;
#ifdef TSC_THREADS
    pthread_mutex_unlock(&tsc_no_gc_chunks_mutex);
#endif
    return p;
}
#endif

#ifdef TSC_THREADS
#include <pthread.h>

static pthread_t g_main_thread;
static bool g_main_thread_set = false;
static pthread_mutex_t g_runtime_mutex;
static pthread_mutex_t g_loop_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_loop_cond = PTHREAD_COND_INITIALIZER;

/* Cross-thread posts from dispatch workers to the main event loop. The entry
 * buffer is GC-allocated and rooted by a static, and boxed values keep a raw
 * `keepalive` pointer copy so the conservative collector can see the payload
 * (NaN-boxed words are not recognized as pointers during scanning). */
typedef enum {
    TSC_CROSS_SETTLE,
    TSC_CROSS_MICROTASK,
    TSC_CROSS_NEXT_TICK,
    TSC_CROSS_IMMEDIATE,
    TSC_CROSS_TIMEOUT,
    TSC_CROSS_RAW_TIMEOUT,
} tsc_cross_kind_t;
typedef struct {
    tsc_cross_kind_t kind;
    tsc_promise_t* promise;
    tsc_value_t value;
    void* keepalive;
    bool is_error;
    void (*fn)(void*);
    void* env;
    double delay;
} tsc_cross_entry_t;
static tsc_cross_entry_t* g_cross_queue = NULL;
static size_t g_cross_len = 0;
static size_t g_cross_cap = 0;
/* Dispatch tasks scheduled but not yet settled on the main loop. */
static size_t g_dispatch_outstanding = 0;

static _Thread_local size_t g_runtime_lock_depth;
#ifndef TSC_NO_GC
static void boxed_stack_thread_register(void);
#endif
void tsc_runtime_lock(void) {
#ifndef TSC_NO_GC
    boxed_stack_thread_register();
#endif
    pthread_mutex_lock(&g_runtime_mutex);++g_runtime_lock_depth;
}
void tsc_runtime_unlock(void) { --g_runtime_lock_depth;pthread_mutex_unlock(&g_runtime_mutex); }
size_t tsc_runtime_suspend(void){size_t depth=g_runtime_lock_depth;while(g_runtime_lock_depth)tsc_runtime_unlock();return depth;}
void tsc_runtime_resume(size_t depth){while(depth--)tsc_runtime_lock();}
void tsc_agent_checkpoint(void){
    size_t depth=tsc_runtime_suspend();
    if(depth)sched_yield();
    tsc_runtime_resume(depth);
}
void tsc_runtime_wake_event_loop(void){pthread_mutex_lock(&g_loop_mutex);pthread_cond_broadcast(&g_loop_cond);pthread_mutex_unlock(&g_loop_mutex);}

bool tsc_is_main_thread(void) {
    return !g_main_thread_set || pthread_equal(pthread_self(), g_main_thread);
}

static void tsc_cross_post(tsc_cross_entry_t entry) {
    if (value_is_box(entry.value)) entry.keepalive = value_ptr(entry.value);
    pthread_mutex_lock(&g_loop_mutex);
    if (g_cross_len == g_cross_cap) {
        size_t next = g_cross_cap ? g_cross_cap * 2 : 8;
        tsc_cross_entry_t* entries = (tsc_cross_entry_t*)TSC_GC_REALLOC(g_cross_queue, tsc_alloc_size((size_t)(next), sizeof(tsc_cross_entry_t)));
        if (!entries) tsc_panic("dispatch: out of memory");
        g_cross_queue = entries;
        g_cross_cap = next;
    }
    g_cross_queue[g_cross_len++] = entry;
    pthread_cond_broadcast(&g_loop_cond);
    pthread_mutex_unlock(&g_loop_mutex);
}

void tsc_cross_post_settle(tsc_promise_t* p, tsc_value_t value, bool is_error) {
    tsc_cross_entry_t entry = {0};
    entry.kind = TSC_CROSS_SETTLE;
    entry.promise = p;
    entry.value = value;
    entry.is_error = is_error;
    tsc_cross_post(entry);
}

void tsc_dispatch_task_scheduled(void) {
    pthread_mutex_lock(&g_loop_mutex);
    g_dispatch_outstanding++;
    pthread_mutex_unlock(&g_loop_mutex);
}

static bool tsc_dispatch_pending(void) {
    if(tsc_agent_owns_jobs())return false;
    pthread_mutex_lock(&g_loop_mutex);
    bool pending = g_dispatch_outstanding > 0 || g_cross_len > 0;
    pthread_mutex_unlock(&g_loop_mutex);
    return pending;
}

/* Runs on the main thread: move cross-posted work into the regular loop
 * queues and settle dispatch promises. */
static void tsc_drain_cross_queue(void) {
    if(tsc_agent_owns_jobs())return;
    for (;;) {
        pthread_mutex_lock(&g_loop_mutex);
        if (g_cross_len == 0) {
            pthread_mutex_unlock(&g_loop_mutex);
            return;
        }
        tsc_cross_entry_t entry = g_cross_queue[0];
        memmove(g_cross_queue, g_cross_queue + 1, (g_cross_len - 1) * sizeof(tsc_cross_entry_t));
        g_cross_len--;
        /* The live prefix owns queued payloads. The consumed tail must not
         * retain a Promise, callback environment or decoded value root. */
        g_cross_queue[g_cross_len] = (tsc_cross_entry_t){0};
        if (entry.kind == TSC_CROSS_SETTLE && g_dispatch_outstanding > 0) g_dispatch_outstanding--;
        pthread_mutex_unlock(&g_loop_mutex);
        switch (entry.kind) {
            case TSC_CROSS_SETTLE:
                if (entry.is_error) tsc_promise_reject_in_place(entry.promise, entry.value);
                else tsc_promise_fulfill_in_place(entry.promise, entry.value);
                break;
            case TSC_CROSS_MICROTASK: tsc_queue_microtask(entry.fn, entry.env); break;
            case TSC_CROSS_NEXT_TICK: tsc_process_next_tick(entry.fn, entry.env); break;
            case TSC_CROSS_IMMEDIATE: tsc_set_immediate(entry.fn, entry.env); break;
            case TSC_CROSS_TIMEOUT: tsc_set_timeout(entry.fn, entry.env, entry.delay); break;
            case TSC_CROSS_RAW_TIMEOUT: tsc_set_timeout_unbounded(entry.fn,entry.env,entry.delay);break;
        }
    }
}
#else
void tsc_runtime_lock(void) {}
void tsc_runtime_unlock(void) {}
size_t tsc_runtime_suspend(void){return 0;}
void tsc_runtime_resume(size_t depth){(void)depth;}
void tsc_agent_checkpoint(void){}
void tsc_runtime_wake_event_loop(void){}
bool tsc_is_main_thread(void) { return true; }
void tsc_cross_post_settle(tsc_promise_t* p, tsc_value_t value, bool is_error) {
    if (is_error) tsc_promise_reject_in_place(p, value);
    else tsc_promise_fulfill_in_place(p, value);
}
void tsc_dispatch_task_scheduled(void) {}
#endif

/* Try/throw stacks and queued jobs belong to the retained current agent. */
static struct timespec g_boot_time;
static bool g_boot_time_set = false;
static bool g_dynamic_stats_enabled = false;
bool g_shape_diagnostics_enabled = false;
static uint64_t g_dynamic_stats[TSC_DYNAMIC_STAT_COUNT];

typedef struct {
    tsc_abort_callback_fn_t fn;
    void* env;
} tsc_abort_callback_t;

typedef struct { tsc_value_t value; void* root; } tsc_abort_listener_t;

typedef struct {
    tsc_object_t* signal;
    tsc_object_t* controller;
    bool aborted;
    tsc_abort_callback_t* callbacks;
    size_t callback_len;
    size_t callback_cap;
    tsc_promise_t** promises;
    size_t promise_len;
    size_t promise_cap;
    double* timeout_ids;
    size_t timeout_len;
    size_t timeout_cap;
    double* immediate_ids;
    size_t immediate_len;
    size_t immediate_cap;
    tsc_abort_listener_t* listeners;
    size_t listener_len;
    size_t listener_cap;
} tsc_abort_controller_state_t;

static tsc_abort_controller_state_t* abort_signal_state(tsc_value_t signal) {
    if (!value_is_box(signal) || value_tag(signal) != TSC_VALUE_TAG_OBJECT) return NULL;
    tsc_object_t* object = (tsc_object_t*)value_ptr(signal);
    return object && object->is_abort_signal && object->class_ptr ? (tsc_abort_controller_state_t*)object->class_ptr : NULL;
}

bool tsc_abort_signal_is_native(tsc_value_t signal) {
    return abort_signal_state(signal) != NULL;
}

tsc_value_t tsc_abort_error_value(void) {
    tsc_error_t* error = tsc_error_new_named(
        tsc_str_from_lit("AbortError", 10),
        tsc_str_from_lit("This operation was aborted", 26)
    );
    tsc_error_set_value_field(error,TSC_ERROR_VALUE_FIELD_code,tsc_value_num(20.0));
    return tsc_value_error(error);
}

static tsc_value_t abort_controller_abort(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)env;
    tsc_object_t* owner=value_is_object_value(this_arg)?value_ptr(this_arg):NULL;
    if (!owner || !owner->is_abort_controller || owner->is_proxy || !owner->class_ptr)
        tsc_throw_error(TSC_ERROR_TYPE,tsc_str_from_cstr("incompatible AbortController receiver"));
    tsc_abort_controller_state_t* state=owner->class_ptr;
    if (state->aborted) return tsc_value_undefined();
    state->aborted = true;
    tsc_value_t reason = args && args->len > 0
        ? TSC_ARR(tsc_value_t, args, 0)
        : tsc_value_undefined();
    if (tsc_value_is_undefined(reason)) reason = tsc_abort_error_value();
    tsc_object_set(state->signal, tsc_str_from_lit("aborted", 7), tsc_value_bool(true));
    tsc_object_set(state->signal, tsc_str_from_lit("reason", 6), reason);
    tsc_object_t* event = tsc_object_new();
    tsc_object_set(event, tsc_str_from_lit("type", 4), tsc_value_string(tsc_str_from_lit("abort", 5)));
    tsc_object_set(event, tsc_str_from_lit("target", 6), tsc_value_object(state->signal));
    tsc_array_t* event_args = tsc_array_new(sizeof(tsc_value_t), 1);
    tsc_value_t event_value = tsc_value_object(event);
    tsc_array_push_raw(event_args, &event_value);
    for (size_t i = 0; i < state->listener_len; i++) {
        if (tsc_value_is_callable(state->listeners[i].value)) {
            (void)tsc_value_apply_function(
                state->listeners[i].value,
                tsc_value_object(state->signal),
                tsc_value_array(event_args)
            );
        }
    }
    tsc_value_t onabort = tsc_value_get_prop(
        tsc_value_object(state->signal),
        tsc_str_from_lit("onabort", 7)
    );
    if (tsc_value_is_callable(onabort)) {
        (void)tsc_value_apply_function(
            onabort,
            tsc_value_object(state->signal),
            tsc_value_array(event_args)
        );
    }
    if (state->listener_len) memset(state->listeners,0,state->listener_len*sizeof(*state->listeners));
    state->listener_len = 0;
    for (size_t i = 0; i < state->callback_len; i++) {
        if (state->callbacks[i].fn) {
            state->callbacks[i].fn(state->callbacks[i].env);
        }
    }
    state->callback_len = 0;
    for (size_t i = 0; i < state->promise_len; i++) {
        tsc_promise_reject_in_place(state->promises[i], reason);
    }
    state->promise_len = 0;
    for (size_t i = 0; i < state->timeout_len; i++) {
        tsc_clear_timeout(state->timeout_ids[i]);
    }
    state->timeout_len = 0;
    for (size_t i = 0; i < state->immediate_len; i++) {
        tsc_clear_immediate(state->immediate_ids[i]);
    }
    state->immediate_len = 0;
    return tsc_value_undefined();
}

static tsc_value_t abort_signal_add_event_listener(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_abort_controller_state_t* state = (tsc_abort_controller_state_t*)env;
    tsc_value_t type = args && args->len > 0 ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
    tsc_value_t listener = args && args->len > 1 ? TSC_ARR(tsc_value_t, args, 1) : tsc_value_undefined();
    if (!state || !tsc_str_eq(tsc_value_to_string(type), tsc_str_from_lit("abort", 5)) || !tsc_value_is_callable(listener)) {
        return tsc_value_undefined();
    }
    if (state->aborted) {
        tsc_object_t* event = tsc_object_new();
        tsc_object_set(event, tsc_str_from_lit("type", 4), tsc_value_string(tsc_str_from_lit("abort", 5)));
        tsc_array_t* event_args = tsc_array_new(sizeof(tsc_value_t), 1);
        tsc_value_t event_value = tsc_value_object(event);
        tsc_array_push_raw(event_args, &event_value);
        (void)tsc_value_apply_function(listener, tsc_value_object(state->signal), tsc_value_array(event_args));
        return tsc_value_undefined();
    }
    if (state->listener_len == state->listener_cap) {
        size_t next = state->listener_cap ? state->listener_cap * 2 : 4;
        state->listeners = (tsc_abort_listener_t*)TSC_GC_REALLOC(state->listeners, tsc_alloc_size((size_t)(next), sizeof(*state->listeners)));
        state->listener_cap = next;
    }
    state->listeners[state->listener_len++] = (tsc_abort_listener_t){listener,tsc_value_gc_root(listener)};
    return tsc_value_undefined();
}

static tsc_value_t abort_signal_remove_event_listener(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_abort_controller_state_t* state = (tsc_abort_controller_state_t*)env;
    tsc_value_t type = args && args->len > 0 ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
    tsc_value_t listener = args && args->len > 1 ? TSC_ARR(tsc_value_t, args, 1) : tsc_value_undefined();
    if (!state || !tsc_str_eq(tsc_value_to_string(type), tsc_str_from_lit("abort", 5))) {
        return tsc_value_undefined();
    }
    for (size_t i = 0; i < state->listener_len; i++) {
        if (tsc_value_object_is(state->listeners[i].value, listener)) {
            memmove(
                state->listeners + i,
                state->listeners + i + 1,
                (state->listener_len - i - 1) * sizeof(*state->listeners)
            );
            state->listener_len--;
            state->listeners[state->listener_len]=(tsc_abort_listener_t){0};
            break;
        }
    }
    return tsc_value_undefined();
}

static tsc_value_t abort_signal_throw_if_aborted(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_abort_controller_state_t* state = (tsc_abort_controller_state_t*)env;
    if (state && state->aborted) {
        tsc_value_t reason = tsc_value_get_prop(
            tsc_value_object(state->signal),
            tsc_str_from_lit("reason", 6)
        );
        tsc_throw_value(reason);
    }
    return tsc_value_undefined();
}

tsc_value_t tsc_abort_controller_new(void) {
    tsc_abort_controller_state_t* state = (tsc_abort_controller_state_t*)TSC_GC_MALLOC(sizeof(tsc_abort_controller_state_t));
    state->signal = tsc_object_new_class(state);
    state->signal->is_abort_signal = true;
    state->controller = NULL;
    state->aborted = false;
    state->callbacks = NULL;
    state->callback_len = 0;
    state->callback_cap = 0;
    state->promises = NULL;
    state->promise_len = 0;
    state->promise_cap = 0;
    state->timeout_ids = NULL;
    state->timeout_len = 0;
    state->timeout_cap = 0;
    state->immediate_ids = NULL;
    state->immediate_len = 0;
    state->immediate_cap = 0;
    state->listeners = NULL;
    state->listener_len = 0;
    state->listener_cap = 0;
    tsc_object_set(state->signal, tsc_str_from_lit("aborted", 7), tsc_value_bool(false));
    tsc_object_set(state->signal, tsc_str_from_lit("reason", 6), tsc_value_undefined());
    tsc_object_set(state->signal, tsc_str_from_lit("onabort", 7), tsc_value_undefined());
    tsc_object_set(
        state->signal,
        tsc_str_from_lit("throwIfAborted", 14),
        tsc_value_function_builtin_named(
            abort_signal_throw_if_aborted,
            state,
            0.0,
            tsc_str_from_lit("throwIfAborted", 14)
        )
    );
    tsc_object_set(
        state->signal,
        tsc_str_from_lit("addEventListener", 16),
        tsc_value_function_builtin_named(
            abort_signal_add_event_listener,
            state,
            2.0,
            tsc_str_from_lit("addEventListener", 16)
        )
    );
    tsc_object_set(
        state->signal,
        tsc_str_from_lit("removeEventListener", 19),
        tsc_value_function_builtin_named(
            abort_signal_remove_event_listener,
            state,
            2.0,
            tsc_str_from_lit("removeEventListener", 19)
        )
    );

    tsc_object_t* controller = tsc_object_new_class(state);
    controller->is_abort_controller=true;
    tsc_object_set(controller, tsc_str_from_lit("signal", 6), tsc_value_object(state->signal));
    tsc_object_set(
        controller,
        tsc_str_from_lit("abort", 5),
        tsc_value_function_builtin_named(
            abort_controller_abort,
            state,
            0.0,
            tsc_str_from_lit("abort", 5)
        )
    );
    state->controller = controller;
    return tsc_value_object(controller);
}

typedef struct { tsc_value_t constructor, prototype; void* constructor_root; void* prototype_root; } tsc_abort_constructor_t;
static const char abort_constructor_state_key;
static tsc_value_t abort_constructor_call(void* env,tsc_value_t receiver,tsc_array_t* args) {
    (void)env;(void)receiver;(void)args;
    tsc_throw_error(TSC_ERROR_TYPE,tsc_str_from_cstr("AbortController requires new"));
}
static tsc_value_t abort_constructor_construct(void* env,tsc_value_t receiver,tsc_array_t* args) {
    (void)receiver;(void)args;tsc_abort_constructor_t* state=env;
    tsc_value_t prototype=tsc_value_get_prop(tsc_value_current_new_target(),tsc_str_from_lit("prototype",9));
    if(!tsc_value_is_object(prototype))prototype=state->prototype;
    void* volatile prototype_root=tsc_value_gc_root(prototype);
    tsc_value_t value=tsc_abort_controller_new();
    (void)tsc_value_set_prototype_of(value,prototype);(void)prototype_root;return value;
}
tsc_value_t tsc_abort_controller_constructor_value(void) {
    tsc_runtime_lock();
    tsc_abort_constructor_t* state=tsc_realm_state_get(&abort_constructor_state_key);
    if(!state) {
        state=TSC_GC_MALLOC(sizeof(*state));memset(state,0,sizeof(*state));tsc_realm_state_set(&abort_constructor_state_key,state);
        state->prototype=tsc_value_object(tsc_object_new());state->prototype_root=tsc_value_gc_root(state->prototype);
        state->constructor=tsc_value_function_named_kind(abort_constructor_call,abort_constructor_construct,state,0,tsc_str_from_lit("AbortController",15),TSC_FUNCTION_IDENTITY_BUILTIN);
        state->constructor_root=tsc_value_gc_root(state->constructor);
        ((tsc_function_identity_t*)value_ptr(state->constructor))->construct_allocates_receiver=false;
        (void)tsc_value_define_property_desc(state->constructor,tsc_str_from_lit("prototype",9),state->prototype,true,false,true,false,true,false,true);
        (void)tsc_value_define_property_desc(state->prototype,tsc_str_from_lit("constructor",11),state->constructor,true,true,true,false,true,true,true);
    }
    tsc_runtime_unlock();return state->constructor;
}

bool tsc_abort_signal_is_aborted(tsc_value_t signal) {
    tsc_abort_controller_state_t* state = abort_signal_state(signal);
    return state ? state->aborted : false;
}

void tsc_abort_signal_add_callback(tsc_value_t signal, tsc_abort_callback_fn_t fn, void* env) {
    if (!fn) return;
    tsc_abort_controller_state_t* state = abort_signal_state(signal);
    if (!state) return;
    if (state->aborted) {
        fn(env);
        return;
    }
    if (state->callback_len == state->callback_cap) {
        size_t next = state->callback_cap ? state->callback_cap * 2 : 4;
        state->callbacks = (tsc_abort_callback_t*)TSC_GC_REALLOC(state->callbacks, tsc_alloc_size((size_t)(next), sizeof(tsc_abort_callback_t)));
        state->callback_cap = next;
    }
    state->callbacks[state->callback_len].fn = fn;
    state->callbacks[state->callback_len].env = env;
    state->callback_len++;
}

void tsc_abort_signal_add_promise(tsc_value_t signal, tsc_promise_t* promise) {
    if (!promise) return;
    tsc_abort_controller_state_t* state = abort_signal_state(signal);
    if (!state) return;
    if (state->aborted) {
        tsc_promise_reject_in_place(promise, tsc_value_get_prop(tsc_value_object(state->signal), tsc_str_from_lit("reason", 6)));
        return;
    }
    if (state->promise_len == state->promise_cap) {
        size_t next = state->promise_cap ? state->promise_cap * 2 : 4;
        state->promises = (tsc_promise_t**)TSC_GC_REALLOC(state->promises, tsc_alloc_size((size_t)(next), sizeof(tsc_promise_t*)));
        state->promise_cap = next;
    }
    state->promises[state->promise_len++] = promise;
}

void tsc_abort_signal_add_timeout(tsc_value_t signal, double timeout_id) {
    if (timeout_id <= 0.0) return;
    tsc_abort_controller_state_t* state = abort_signal_state(signal);
    if (!state) return;
    if (state->aborted) {
        tsc_clear_timeout(timeout_id);
        return;
    }
    if (state->timeout_len == state->timeout_cap) {
        size_t next = state->timeout_cap ? state->timeout_cap * 2 : 4;
        state->timeout_ids = (double*)TSC_GC_REALLOC(state->timeout_ids, tsc_alloc_size((size_t)(next), sizeof(double)));
        state->timeout_cap = next;
    }
    state->timeout_ids[state->timeout_len++] = timeout_id;
}

void tsc_abort_signal_add_immediate(tsc_value_t signal, double immediate_id) {
    if (immediate_id <= 0.0) return;
    tsc_abort_controller_state_t* state = abort_signal_state(signal);
    if (!state) return;
    if (state->aborted) {
        tsc_clear_immediate(immediate_id);
        return;
    }
    if (state->immediate_len == state->immediate_cap) {
        size_t next = state->immediate_cap ? state->immediate_cap * 2 : 4;
        state->immediate_ids = (double*)TSC_GC_REALLOC(state->immediate_ids, tsc_alloc_size((size_t)(next), sizeof(double)));
        state->immediate_cap = next;
    }
    state->immediate_ids[state->immediate_len++] = immediate_id;
}

/* Forward decls for helpers used across sections. */
tsc_str_t* str_alloc(size_t len);
tsc_str_t* str_from_base64_bytes(const uint8_t* data, size_t len);
char* cstr_dup(const tsc_str_t* s);
void replace_append(char** out, size_t* pos, size_t* cap, const char* data, size_t len);
tsc_array_t* value_array_from_string_array(const tsc_array_t* strings);
bool tsc_object_define_desc(tsc_object_t* o, tsc_str_t* key, tsc_value_t value, bool has_value, bool writable, bool has_writable, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);

bool str_lit_eq(const tsc_str_t* s, const char* lit) {
    size_t n = strlen(lit);
    return s && !s->symbol_key && s->len == n && memcmp(s->data, lit, n) == 0;
}

static void tsc_dynamic_stats_report(void) {
    if (!g_dynamic_stats_enabled) return;
    fprintf(
        stderr,
        "tsc dynamic stats: get_prop=%" PRIu64 " get_prop_receiver=%" PRIu64 " set_prop=%" PRIu64 " set_prop_receiver=%" PRIu64 " has_prop=%" PRIu64 " delete_prop=%" PRIu64 " own_keys=%" PRIu64 " get_own_property_descriptor=%" PRIu64 " object_shape_updates=%" PRIu64 " prop_cache_hits=%" PRIu64 " prop_cache_misses=%" PRIu64 "\n",
        g_dynamic_stats[TSC_DYNAMIC_STAT_GET_PROP],
        g_dynamic_stats[TSC_DYNAMIC_STAT_GET_PROP_RECEIVER],
        g_dynamic_stats[TSC_DYNAMIC_STAT_SET_PROP],
        g_dynamic_stats[TSC_DYNAMIC_STAT_SET_PROP_RECEIVER],
        g_dynamic_stats[TSC_DYNAMIC_STAT_HAS_PROP],
        g_dynamic_stats[TSC_DYNAMIC_STAT_DELETE_PROP],
        g_dynamic_stats[TSC_DYNAMIC_STAT_OWN_KEYS],
        g_dynamic_stats[TSC_DYNAMIC_STAT_GET_OWN_PROPERTY_DESCRIPTOR],
        g_dynamic_stats[TSC_DYNAMIC_STAT_OBJECT_SHAPE_UPDATE],
        g_dynamic_stats[TSC_DYNAMIC_STAT_PROP_CACHE_HIT],
        g_dynamic_stats[TSC_DYNAMIC_STAT_PROP_CACHE_MISS]
    );
}

void tsc_dynamic_stat_hit(tsc_dynamic_stat_kind_t kind) {
    if (!g_dynamic_stats_enabled || kind < 0 || kind >= TSC_DYNAMIC_STAT_COUNT) return;
    g_dynamic_stats[kind]++;
}

#ifndef TSC_NO_GC
static void boxed_stack_roots_install(void);
#endif
void tsc_bootstrap(int argc, char** argv) {
    TSC_GC_INIT();
#ifndef TSC_NO_GC
    boxed_stack_roots_install();
    /* Failed heap expansion is a catchable RangeError for the operations
     * that permit it; the collector's own warnings never reach stderr. */
    if (!getenv("TSC_GC_WARNINGS")) GC_set_warn_proc(GC_ignore_warn_proc);
#endif
#ifdef TSC_THREADS
#ifndef TSC_NO_GC
    GC_allow_register_threads();
#endif
    g_main_thread = pthread_self();
    g_main_thread_set = true;
    /* Recursive: lazy-singleton init paths re-enter through shape creation. */
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_runtime_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
#endif
    tsc_argc = argc;
    tsc_argv = argv;
    const char* dynamic_stats = getenv("TSC_DYNAMIC_STATS");
    if (dynamic_stats && dynamic_stats[0] != '\0' && strcmp(dynamic_stats, "0") != 0) {
        g_dynamic_stats_enabled = true;
        atexit(tsc_dynamic_stats_report);
    }
    const char* shape_diags = getenv("TSC_SHAPE_DIAGNOSTICS");
    if (shape_diags && shape_diags[0] != '\0' && strcmp(shape_diags, "0") != 0) {
        g_shape_diagnostics_enabled = true;
    }
    srand((unsigned)time(NULL));
    if (clock_gettime(CLOCK_MONOTONIC, &g_boot_time) == 0) {
        g_boot_time_set = true;
    }
    (void)tsc_realm_current();
}

_Noreturn void tsc_alloc_failure(size_t n) {
    char text[96];
    int length = snprintf(text, sizeof text, "tsc: fatal: cannot allocate %zu bytes\n", n);
    for (size_t done = 0; length > 0 && done < (size_t)length;) {
        ssize_t written = write(STDERR_FILENO, text + done, (size_t)length - done);
        if (written > 0) done += (size_t)written;
        else if (written < 0 && errno == EINTR) continue;
        else break;
    }
    abort();
}

_Noreturn void tsc_panic(const char* msg) {
    fputs("tsc: panic: ", stderr);
    fputs(msg, stderr);
    fputc('\n', stderr);
    abort();
}

void tsc_process_exit(double code) {
    int c = 0;
    if (!isnan(code) && !isinf(code)) c = (int)code;
    exit(c);
}

tsc_array_t* tsc_process_argv(void) {
    tsc_array_t* a = tsc_array_new(sizeof(tsc_str_t*), (size_t)tsc_argc);
    for (int i = 0; i < tsc_argc; i++) {
        tsc_str_t* s = tsc_str_from_cstr(tsc_argv[i]);
        tsc_array_push_raw(a, &s);
    }
    return a;
}

tsc_str_t* tsc_process_argv0(void) {
    return tsc_argc > 0 ? tsc_str_from_cstr(tsc_argv[0]) : tsc_str_from_lit("", 0);
}

tsc_array_t* tsc_process_exec_argv(void) {
    return tsc_array_new(sizeof(tsc_str_t*), 1);
}

static tsc_set_t* cached_allowed_flags = NULL;
tsc_set_t* tsc_process_allowed_node_environment_flags(void) {
    if (!cached_allowed_flags) {
        tsc_set_t* s = tsc_set_new(sizeof(tsc_str_t*), TSC_KEY_STR, 5);
        tsc_str_t* f1 = tsc_str_from_lit("--inspect", 9);
        tsc_set_add_raw(s, &f1);
        tsc_str_t* f2 = tsc_str_from_lit("--inspect-brk", 13);
        tsc_set_add_raw(s, &f2);
        tsc_str_t* f3 = tsc_str_from_lit("--require", 9);
        tsc_set_add_raw(s, &f3);
        tsc_str_t* f4 = tsc_str_from_lit("--loader", 8);
        tsc_set_add_raw(s, &f4);
        tsc_str_t* f5 = tsc_str_from_lit("--enable-source-maps", 20);
        tsc_set_add_raw(s, &f5);
        cached_allowed_flags = s;
    }
    return cached_allowed_flags;
}

tsc_str_t* tsc_process_version(void) {
    return tsc_str_from_lit("v0.0.0-tsc2c", 12);
}

tsc_value_t tsc_process_versions(void) {
    tsc_object_t* out = tsc_object_new();
    tsc_object_set(out, tsc_str_from_lit("node", 4), tsc_value_string(tsc_str_from_lit("0.0.0-tsc2c", 11)));
    tsc_object_set(out, tsc_str_from_lit("openssl", 7), tsc_value_string(tsc_str_from_cstr(OPENSSL_VERSION_TEXT)));
    tsc_object_set(out, tsc_str_from_lit("tsc2c", 5), tsc_value_string(tsc_str_from_lit("0.0.0", 5)));
    return tsc_value_object(out);
}

tsc_value_t tsc_process_release(void) {
    tsc_object_t* out = tsc_object_new();
    tsc_object_set(out, tsc_str_from_lit("name", 4), tsc_value_string(tsc_str_from_lit("node", 4)));
    tsc_object_set(out, tsc_str_from_lit("sourceUrl", 9), tsc_value_string(tsc_str_from_lit("", 0)));
    tsc_object_set(out, tsc_str_from_lit("headersUrl", 10), tsc_value_string(tsc_str_from_lit("", 0)));
    tsc_object_set(out, tsc_str_from_lit("libUrl", 6), tsc_value_string(tsc_str_from_lit("", 0)));
    return tsc_value_object(out);
}

tsc_value_t tsc_process_features(void) {
    tsc_object_t* out = tsc_object_new();
    tsc_object_set(out, tsc_str_from_lit("inspector", 9), tsc_value_bool(false));
    tsc_object_set(out, tsc_str_from_lit("debug", 5), tsc_value_bool(false));
    tsc_object_set(out, tsc_str_from_lit("uv", 2), tsc_value_bool(false));
    tsc_object_set(out, tsc_str_from_lit("ipv6", 4), tsc_value_bool(false));
    tsc_object_set(out, tsc_str_from_lit("tls", 3), tsc_value_bool(false));
    tsc_object_set(out, tsc_str_from_lit("tls_alpn", 8), tsc_value_bool(false));
    tsc_object_set(out, tsc_str_from_lit("tls_sni", 7), tsc_value_bool(false));
    tsc_object_set(out, tsc_str_from_lit("tls_ocsp", 8), tsc_value_bool(false));
    tsc_object_set(out, tsc_str_from_lit("cached_builtins", 15), tsc_value_bool(false));
    return tsc_value_object(out);
}

/* A NUL-bearing name can never alias another variable: reads find nothing,
 * deletes are no-ops and writes fail closed. */
tsc_str_t* tsc_process_env_get(const tsc_str_t* name) {
    if (!tsc_os_text_valid(name)) return NULL;
    char* key = cstr_dup(name);
    const char* v = getenv(key);
    tsc_str_t* result = v ? tsc_str_from_cstr(v) : NULL;
    free(key);
    return result;
}

tsc_value_t tsc_process_env_get_value(const tsc_str_t* name) {
    tsc_str_t* value = tsc_process_env_get(name);
    return value ? tsc_value_string(value) : tsc_value_undefined();
}

void tsc_process_env_set(const tsc_str_t* name, const tsc_str_t* value) {
    if (!value && !tsc_os_text_valid(name)) return;
    if (!tsc_os_text_valid(name) || !tsc_os_text_valid(value)) {
        tsc_str_t* subject = tsc_str_concat(tsc_str_concat(tsc_str_from_lit("property 'process.env['", 23), (tsc_str_t*)name), tsc_str_from_lit("']'", 3));
        tsc_throw_value(tsc_os_nul_error_subject(tsc_os_text_valid(name) ? value : name, subject, TSC_OS_TEXT_STRING));
    }
    char* key = cstr_dup(name);
    if (!value) {
        int r = unsetenv(key);
        bool is_tz = strcmp(key, "TZ") == 0;
        free(key);
        if (r != 0) tsc_throw_str(tsc_str_from_cstr("process.env: could not unset variable"));
        if (is_tz) tzset();
        return;
    }
    char* val = cstr_dup(value);
    int r = setenv(key, val, 1);
    bool is_tz = strcmp(key, "TZ") == 0;
    free(key);
    free(val);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("process.env: could not set variable"));
    if (is_tz) tzset();
}

bool tsc_process_env_unset(const tsc_str_t* name) {
    if (!tsc_os_text_valid(name)) return true;
    char* key = cstr_dup(name);
    int r = unsetenv(key);
    bool is_tz = strcmp(key, "TZ") == 0;
    free(key);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("process.env: could not unset variable"));
    if (is_tz) tzset();
    return true;
}

tsc_str_t* tsc_process_cwd(void) {
    char buf[4096];
    if (getcwd(buf, sizeof buf)) {
        return tsc_str_from_cstr(buf);
    }
    return tsc_str_from_lit("/", 1);
}

void tsc_process_chdir(const tsc_str_t* directory) {
    char* path = tsc_os_cstr(directory, "argument 'directory'", TSC_OS_TEXT_STRING);
    int r = chdir(path);
    free(path);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("process.chdir: could not change directory"));
}

double tsc_process_pid(void) {
    return (double)getpid();
}

double tsc_process_ppid(void) {
    return (double)getppid();
}

double tsc_process_getuid(void) {
    return (double)getuid();
}

double tsc_process_getgid(void) {
    return (double)getgid();
}

double tsc_process_geteuid(void) {
    return (double)geteuid();
}

double tsc_process_getegid(void) {
    return (double)getegid();
}

tsc_array_t* tsc_process_getgroups(void) {
    int n = getgroups(0, NULL);
    if (n < 0) tsc_throw_str(tsc_str_from_cstr("process.getgroups: could not read groups"));

    gid_t* groups = NULL;
    if (n > 0) {
        groups = (gid_t*)TSC_GC_MALLOC_ATOMIC(tsc_alloc_size((size_t)((size_t)n), sizeof(gid_t)));
        n = getgroups(n, groups);
        if (n < 0) tsc_throw_str(tsc_str_from_cstr("process.getgroups: could not read groups"));
    }

    gid_t effective = getegid();
    bool has_effective = false;
    for (int i = 0; i < n; i++) {
        if (groups[i] == effective) {
            has_effective = true;
            break;
        }
    }

    tsc_array_t* out = tsc_array_new(sizeof(double), (size_t)n + (has_effective ? 0 : 1));
    for (int i = 0; i < n; i++) {
        double group_id = (double)groups[i];
        tsc_array_push_raw(out, &group_id);
    }
    if (!has_effective) {
        double group_id = (double)effective;
        tsc_array_push_raw(out, &group_id);
    }
    return out;
}

double tsc_process_umask_get(void) {
    mode_t old_mask = umask(0);
    umask(old_mask);
    return (double)old_mask;
}

double tsc_process_umask_set(double mask) {
    mode_t next = (mode_t)((isnan(mask) || isinf(mask) || mask < 0) ? 0 : (int)mask);
    return (double)umask(next);
}

double tsc_process_uptime(void) {
    if (!g_boot_time_set) return 0.0;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0.0;
    double seconds = (double)(now.tv_sec - g_boot_time.tv_sec);
    seconds += (double)(now.tv_nsec - g_boot_time.tv_nsec) / 1e9;
    return seconds < 0.0 ? 0.0 : seconds;
}

static double process_memory_usage_rss(void) {
    double rss = 0.0;
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
#if defined(__APPLE__)
        rss = (double)usage.ru_maxrss;
#else
        rss = (double)usage.ru_maxrss * 1024.0;
#endif
    }
    return rss;
}

double tsc_process_memory_usage_rss(void) {
    return process_memory_usage_rss();
}

tsc_value_t tsc_process_memory_usage(void) {
    double rss = process_memory_usage_rss();
    tsc_object_t* out = tsc_object_new();
    tsc_object_set(out, tsc_str_from_lit("rss", 3), tsc_value_num(rss));
    tsc_object_set(out, tsc_str_from_lit("heapTotal", 9), tsc_value_num(0.0));
    tsc_object_set(out, tsc_str_from_lit("heapUsed", 8), tsc_value_num(0.0));
    tsc_object_set(out, tsc_str_from_lit("external", 8), tsc_value_num(0.0));
    tsc_object_set(out, tsc_str_from_lit("arrayBuffers", 12), tsc_value_num(0.0));
    return tsc_value_object(out);
}

static void process_cpu_usage_raw(double* user, double* system) {
    *user = 0.0;
    *system = 0.0;
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        *user = (double)usage.ru_utime.tv_sec * 1000000.0 + (double)usage.ru_utime.tv_usec;
        *system = (double)usage.ru_stime.tv_sec * 1000000.0 + (double)usage.ru_stime.tv_usec;
    }
}

static double process_cpu_previous_field(tsc_value_t previous, const char* key, size_t key_len) {
    if (!value_is_box(previous) || value_tag(previous) != TSC_VALUE_TAG_OBJECT) {
        tsc_throw_str(tsc_str_from_cstr("process.cpuUsage previous value must be an object"));
    }
    tsc_value_t value = tsc_object_get((tsc_object_t*)value_ptr(previous), tsc_str_from_lit(key, key_len));
    if (value_is_box(value)) {
        tsc_throw_str(tsc_str_from_cstr("process.cpuUsage previous value must contain numeric user and system fields"));
    }
    return value_as_num(value);
}

static tsc_value_t process_cpu_usage_object(double user, double system) {
    tsc_object_t* out = tsc_object_new();
    tsc_object_set(out, tsc_str_from_lit("user", 4), tsc_value_num(user));
    tsc_object_set(out, tsc_str_from_lit("system", 6), tsc_value_num(system));
    return tsc_value_object(out);
}

tsc_value_t tsc_process_cpu_usage(void) {
    double user = 0.0;
    double system = 0.0;
    process_cpu_usage_raw(&user, &system);
    return process_cpu_usage_object(user, system);
}

tsc_value_t tsc_process_cpu_usage_diff(tsc_value_t previous) {
    if (tsc_value_is_nullish(previous)) {
        return tsc_process_cpu_usage();
    }
    double user = 0.0;
    double system = 0.0;
    process_cpu_usage_raw(&user, &system);
    user -= process_cpu_previous_field(previous, "user", 4);
    system -= process_cpu_previous_field(previous, "system", 6);
    return process_cpu_usage_object(user, system);
}

tsc_value_t tsc_process_resource_usage(void) {
    struct rusage usage;
    memset(&usage, 0, sizeof usage);
    (void)getrusage(RUSAGE_SELF, &usage);

    tsc_object_t* out = tsc_object_new();
    tsc_object_set(out, tsc_str_from_lit("userCPUTime", 11), tsc_value_num((double)usage.ru_utime.tv_sec * 1000000.0 + (double)usage.ru_utime.tv_usec));
    tsc_object_set(out, tsc_str_from_lit("systemCPUTime", 13), tsc_value_num((double)usage.ru_stime.tv_sec * 1000000.0 + (double)usage.ru_stime.tv_usec));
    tsc_object_set(out, tsc_str_from_lit("maxRSS", 6), tsc_value_num((double)usage.ru_maxrss));
    tsc_object_set(out, tsc_str_from_lit("sharedMemorySize", 16), tsc_value_num((double)usage.ru_ixrss));
    tsc_object_set(out, tsc_str_from_lit("unsharedDataSize", 16), tsc_value_num((double)usage.ru_idrss));
    tsc_object_set(out, tsc_str_from_lit("unsharedStackSize", 17), tsc_value_num((double)usage.ru_isrss));
    tsc_object_set(out, tsc_str_from_lit("minorPageFault", 14), tsc_value_num((double)usage.ru_minflt));
    tsc_object_set(out, tsc_str_from_lit("majorPageFault", 14), tsc_value_num((double)usage.ru_majflt));
    tsc_object_set(out, tsc_str_from_lit("swappedOut", 10), tsc_value_num((double)usage.ru_nswap));
    tsc_object_set(out, tsc_str_from_lit("fsRead", 6), tsc_value_num((double)usage.ru_inblock));
    tsc_object_set(out, tsc_str_from_lit("fsWrite", 7), tsc_value_num((double)usage.ru_oublock));
    tsc_object_set(out, tsc_str_from_lit("ipcSent", 7), tsc_value_num((double)usage.ru_msgsnd));
    tsc_object_set(out, tsc_str_from_lit("ipcReceived", 11), tsc_value_num((double)usage.ru_msgrcv));
    tsc_object_set(out, tsc_str_from_lit("signalsCount", 12), tsc_value_num((double)usage.ru_nsignals));
    tsc_object_set(out, tsc_str_from_lit("voluntaryContextSwitches", 24), tsc_value_num((double)usage.ru_nvcsw));
    tsc_object_set(out, tsc_str_from_lit("involuntaryContextSwitches", 26), tsc_value_num((double)usage.ru_nivcsw));
    return tsc_value_object(out);
}

bool tsc_process_kill(double pid_value, double signal_value) {
    if (isnan(pid_value) || isinf(pid_value)) {
        tsc_throw_str(tsc_str_from_cstr("process.kill: invalid pid"));
    }
    if (isnan(signal_value) || isinf(signal_value)) {
        tsc_throw_str(tsc_str_from_cstr("process.kill: invalid signal"));
    }
    pid_t pid = (pid_t)pid_value;
    int sig = (int)signal_value;
    if (kill(pid, sig) != 0) {
        tsc_throw_str(tsc_str_from_cstr("process.kill: signal failed"));
    }
    return true;
}

int tsc_posix_signal_number(const tsc_str_t* signal) {
#ifdef SIGHUP
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGHUP", 6))) return SIGHUP;
#endif
#ifdef SIGINT
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGINT", 6))) return SIGINT;
#endif
#ifdef SIGQUIT
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGQUIT", 7))) return SIGQUIT;
#endif
#ifdef SIGILL
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGILL", 6))) return SIGILL;
#endif
#ifdef SIGTRAP
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGTRAP", 7))) return SIGTRAP;
#endif
#ifdef SIGABRT
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGABRT", 7))) return SIGABRT;
#endif
#ifdef SIGBUS
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGBUS", 6))) return SIGBUS;
#endif
#ifdef SIGFPE
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGFPE", 6))) return SIGFPE;
#endif
#ifdef SIGKILL
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGKILL", 7))) return SIGKILL;
#endif
#ifdef SIGUSR1
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGUSR1", 7))) return SIGUSR1;
#endif
#ifdef SIGSEGV
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGSEGV", 7))) return SIGSEGV;
#endif
#ifdef SIGUSR2
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGUSR2", 7))) return SIGUSR2;
#endif
#ifdef SIGPIPE
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGPIPE", 7))) return SIGPIPE;
#endif
#ifdef SIGALRM
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGALRM", 7))) return SIGALRM;
#endif
#ifdef SIGTERM
    if (tsc_str_eq(signal, tsc_str_from_lit("SIGTERM", 7))) return SIGTERM;
#endif
    tsc_throw_str(tsc_str_from_cstr("unsupported POSIX signal"));
    return SIGTERM;
}

tsc_array_t* tsc_process_hrtime(tsc_array_t* previous) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        now.tv_sec = 0;
        now.tv_nsec = 0;
    }
    double seconds = (double)now.tv_sec;
    double nanos = (double)now.tv_nsec;
    if (previous && previous->len >= 2) {
        seconds -= TSC_ARR(double, previous, 0);
        nanos -= TSC_ARR(double, previous, 1);
        if (nanos < 0.0) {
            seconds -= 1.0;
            nanos += 1000000000.0;
        }
        if (seconds < 0.0) {
            seconds = 0.0;
            nanos = 0.0;
        }
    }
    tsc_array_t* out = tsc_array_new(sizeof(double), 2);
    tsc_array_push_raw(out, &seconds);
    tsc_array_push_raw(out, &nanos);
    return out;
}

bool process_stream_write(FILE* f, const tsc_str_t* data) {
    if (!data || data->len == 0) {
        fflush(f);
        return ferror(f) == 0;
    }
    size_t written = fwrite(data->data, 1, data->len, f);
    fflush(f);
    return written == data->len && ferror(f) == 0;
}

bool process_stream_write_bytes(FILE* f, const uint8_t* data, size_t len) {
    if (!data || len == 0) {
        fflush(f);
        return ferror(f) == 0;
    }
    size_t written = fwrite(data, 1, len, f);
    fflush(f);
    return written == len && ferror(f) == 0;
}

typedef struct stdio_completion stdio_completion_t;
typedef struct {stdio_completion_t* pending[2];} stdio_completion_state_t;
struct stdio_completion {
    tsc_value_t callback;
    void* callback_root;
    tsc_array_t* arguments;
    stdio_completion_state_t* state;
    size_t count;
    size_t stream;
};
static const char stdio_completion_state_key;
static void stdio_complete(void* environment){
    stdio_completion_t* volatile completion=environment;
    /* Node clears the stream's batching record before invoking any callbacks. */
    completion->state->pending[completion->stream]=NULL;
    for(size_t index=0;index<completion->count;++index)
        (void)tsc_value_apply_function(completion->callback,tsc_value_undefined(),tsc_value_array(completion->arguments));
}
static void stdio_queue_completion(bool stderr_stream,tsc_value_t callback){
    if(!tsc_value_is_callable(callback))return;
    void* volatile callback_root=tsc_value_gc_root(callback);
    stdio_completion_state_t* state=tsc_realm_state_get(&stdio_completion_state_key);
    if(!state){state=TSC_GC_MALLOC(sizeof(*state));memset(state,0,sizeof(*state));tsc_realm_state_set(&stdio_completion_state_key,state);}
    size_t stream=stderr_stream?1:0;
    stdio_completion_t* completion=state->pending[stream];
    if(completion&&tsc_value_same_value_zero(completion->callback,callback)){++completion->count;return;}
    completion=TSC_GC_MALLOC(sizeof(*completion));memset(completion,0,sizeof(*completion));
    completion->callback=callback;completion->callback_root=callback_root;completion->state=state;completion->stream=stream;completion->count=1;
    state->pending[stream]=completion;
    completion->arguments=tsc_array_new(sizeof(tsc_value_t),1);
    tsc_value_t error=tsc_value_null();tsc_array_push_raw(completion->arguments,&error);
    tsc_process_next_tick(stdio_complete,completion);
    (void)callback_root;
}
static _Noreturn void stdio_argument_error(const char* message,const char* code){
    tsc_error_t* volatile error=tsc_error_new_named(tsc_str_from_lit("TypeError",9),tsc_str_from_cstr(message));
    tsc_error_set_value_field(error,TSC_ERROR_VALUE_FIELD_code,tsc_value_string(tsc_str_from_cstr(code)));
    tsc_throw_value(tsc_value_error(error));
}
static tsc_value_t stdio_argument(const tsc_array_t* arguments,size_t index){
    return arguments&&index<arguments->len?TSC_ARR(tsc_value_t,arguments,index):tsc_value_undefined();
}
bool tsc_process_stdio_write(bool stderr_stream,const tsc_array_t* arguments){
    const tsc_array_t* volatile arguments_root=arguments;
    tsc_value_t chunk=stdio_argument(arguments,0),encoding=stdio_argument(arguments,1),callback=stdio_argument(arguments,2);
    if(tsc_value_is_callable(encoding)){callback=encoding;encoding=tsc_value_undefined();}
    if(tsc_value_same_value_zero(chunk,tsc_value_null()))stdio_argument_error("Stdio write chunk cannot be null","ERR_STREAM_NULL_VALUES");
    if(!tsc_value_is_truthy(encoding))encoding=tsc_value_undefined();
    tsc_str_t* volatile codec=NULL;
    if(!tsc_value_is_undefined(encoding)){
        if(!tsc_str_eq(tsc_value_typeof(encoding),tsc_str_from_lit("string",6)))
            stdio_argument_error("Unknown stdio encoding","ERR_UNKNOWN_ENCODING");
        codec=tsc_str_to_lower(tsc_value_as_string(encoding));
        if(!tsc_str_eq(codec,tsc_str_from_lit("buffer",6))&&!tsc_buffer_is_encoding(codec))
            stdio_argument_error("Unknown stdio encoding","ERR_UNKNOWN_ENCODING");
    }
    tsc_buffer_t* volatile bytes=NULL;
    tsc_buffer_t view_bytes={0};
    if(tsc_str_eq(tsc_value_typeof(chunk),tsc_str_from_lit("string",6))){
        if(codec&&tsc_str_eq(codec,tsc_str_from_lit("buffer",6)))stdio_argument_error("Unknown stdio encoding","ERR_UNKNOWN_ENCODING");
        tsc_str_t* text=tsc_value_as_string(chunk);
        if(!codec||tsc_str_eq(codec,tsc_str_from_lit("utf8",4))||tsc_str_eq(codec,tsc_str_from_lit("utf-8",5)))text=tsc_str_to_well_formed(text);
        bytes=tsc_buffer_from_str(text,codec);
    }else if(tsc_util_types_is_typed_array(chunk))bytes=tsc_value_as_buffer(chunk);
    else if(tsc_util_types_is_array_buffer_view(chunk)){
        tsc_object_t* object=tsc_value_gc_root(chunk);
        if(!object->is_data_view)tsc_throw_error(TSC_ERROR_TYPE,tsc_str_from_cstr("Stdio write operation cannot be represented"));
        tsc_data_view_t* view=object->class_ptr;
        tsc_data_view_witness_t witness=tsc_data_view_witness(view);
        view_bytes.len=witness.length;view_bytes.data=witness.data;view_bytes.data_owner=view->buffer->data;bytes=&view_bytes;
    }
    else stdio_argument_error("Stdio write chunk must be a string or byte view","ERR_INVALID_ARG_TYPE");
    bool result=stderr_stream?tsc_process_stderr_write_buffer(bytes):tsc_process_stdout_write_buffer(bytes);
    if(!result)tsc_throw_error(TSC_ERROR_TYPE,tsc_str_from_cstr("Stdio write operation cannot be represented"));
    stdio_queue_completion(stderr_stream,callback);
    (void)arguments_root;return result;
}

bool tsc_process_stdout_write(const tsc_str_t* data) {
    return process_stream_write(stdout, data);
}

bool tsc_process_stderr_write(const tsc_str_t* data) {
    return process_stream_write(stderr, data);
}

bool tsc_process_stdout_write_buffer(const tsc_buffer_t* data) {
    return data ? process_stream_write_bytes(stdout, data->data, data->len) : process_stream_write_bytes(stdout, NULL, 0);
}

bool tsc_process_stderr_write_buffer(const tsc_buffer_t* data) {
    return data ? process_stream_write_bytes(stderr, data->data, data->len) : process_stream_write_bytes(stderr, NULL, 0);
}

static bool g_stdout_ended = false;
static bool g_stderr_ended = false;

void tsc_process_stdout_end(void) {
    g_stdout_ended = true;
}

void tsc_process_stderr_end(void) {
    g_stderr_ended = true;
}

bool tsc_process_stdout_writable_ended(void) {
    return g_stdout_ended;
}

bool tsc_process_stderr_writable_ended(void) {
    return g_stderr_ended;
}

bool tsc_process_stdio_is_tty(int fd) {
    return isatty(fd) == 1;
}

static double process_stdio_terminal_size(int fd, bool columns) {
#if defined(TIOCGWINSZ)
    struct winsize size;
    if (isatty(fd) == 1 && ioctl(fd, TIOCGWINSZ, &size) == 0) {
        unsigned short value = columns ? size.ws_col : size.ws_row;
        if (value > 0) return (double)value;
    }
#else
    (void)fd;
#endif
    return columns ? 80.0 : 24.0;
}

double tsc_process_stdio_columns(int fd) {
    return process_stdio_terminal_size(fd, true);
}

double tsc_process_stdio_rows(int fd) {
    return process_stdio_terminal_size(fd, false);
}

void tsc_process_next_tick(tsc_next_tick_fn_t fn, void* env) {
    if (!fn) return;
#ifdef TSC_THREADS
    if (!tsc_is_main_thread() && !tsc_agent_owns_jobs()) {
        tsc_cross_entry_t entry = {0};
        entry.kind = TSC_CROSS_NEXT_TICK;
        entry.value = tsc_value_undefined();
        entry.fn = fn;
        entry.env = env;
        tsc_cross_post(entry);
        return;
    }
#endif
    if (g_next_tick_len == g_next_tick_cap) {
        size_t next = g_next_tick_cap ? g_next_tick_cap * 2 : 8;
        tsc_next_tick_entry_t* entries = (tsc_next_tick_entry_t*)TSC_GC_REALLOC(g_next_tick_queue, tsc_alloc_size((size_t)(next), sizeof(tsc_next_tick_entry_t)));
        if (!entries) tsc_panic("process.nextTick: out of memory");
        g_next_tick_queue = entries;
        g_next_tick_cap = next;
    }
    g_next_tick_queue[g_next_tick_len++] = (tsc_next_tick_entry_t){ fn, env };
}

static void tsc_job_checkpoint(void) {
    tsc_weak_job_checkpoint();
    tsc_agent_checkpoint();
}

void tsc_process_drain_next_ticks(void) {
    size_t idx = 0;
    while (idx < g_next_tick_len) {
        tsc_next_tick_entry_t entry = g_next_tick_queue[idx];
        g_next_tick_queue[idx++] = (tsc_next_tick_entry_t){0};
        if (entry.fn) {
            entry.fn(entry.env);
            tsc_job_checkpoint();
        }
    }
    g_next_tick_len = 0;
}

void tsc_queue_microtask(tsc_microtask_fn_t fn, void* env) {
    if (!fn) return;
#ifdef TSC_THREADS
    if (!tsc_is_main_thread() && !tsc_agent_owns_jobs()) {
        tsc_cross_entry_t entry = {0};
        entry.kind = TSC_CROSS_MICROTASK;
        entry.value = tsc_value_undefined();
        entry.fn = fn;
        entry.env = env;
        tsc_cross_post(entry);
        return;
    }
#endif
    if (g_microtask_len == g_microtask_cap) {
        size_t next = g_microtask_cap ? g_microtask_cap * 2 : 8;
        tsc_microtask_entry_t* entries = (tsc_microtask_entry_t*)TSC_GC_REALLOC(g_microtask_queue, tsc_alloc_size((size_t)(next), sizeof(tsc_microtask_entry_t)));
        if (!entries) tsc_panic("queueMicrotask: out of memory");
        g_microtask_queue = entries;
        g_microtask_cap = next;
    }
    g_microtask_queue[g_microtask_len++] = (tsc_microtask_entry_t){ fn, env };
}

void tsc_drain_microtasks(void) {
    size_t idx = 0;
    while (idx < g_microtask_len) {
        tsc_microtask_entry_t entry = g_microtask_queue[idx];
        g_microtask_queue[idx++] = (tsc_microtask_entry_t){0};
        if (entry.fn) entry.fn(entry.env);
        tsc_job_checkpoint();
    }
    g_microtask_len = 0;
}

void tsc_drain_microtasks_and_next_ticks(void) {
    tsc_atomics_schedule_completions();
    tsc_job_checkpoint();
    while (g_next_tick_len > 0 || g_microtask_len > 0) {
        if (g_next_tick_len > 0) {
            tsc_process_drain_next_ticks();
        } else {
            tsc_drain_microtasks();
        }
    }
}

double tsc_set_immediate(tsc_immediate_fn_t fn, void* env) {
    if (!fn) return 0.0;
#ifdef TSC_THREADS
    if (!tsc_is_main_thread() && !tsc_agent_owns_jobs()) {
        tsc_cross_entry_t entry = {0};
        entry.kind = TSC_CROSS_IMMEDIATE;
        entry.value = tsc_value_undefined();
        entry.fn = fn;
        entry.env = env;
        tsc_cross_post(entry);
        return 0.0;
    }
#endif
    if (g_immediate_len == g_immediate_cap) {
        size_t next = g_immediate_cap ? g_immediate_cap * 2 : 8;
        tsc_immediate_entry_t* entries = (tsc_immediate_entry_t*)TSC_GC_REALLOC(g_immediate_queue, tsc_alloc_size((size_t)(next), sizeof(tsc_immediate_entry_t)));
        if (!entries) tsc_panic("setImmediate: out of memory");
        g_immediate_queue = entries;
        g_immediate_cap = next;
    }
    double id = g_next_timer_id++;
    g_immediate_queue[g_immediate_len++] = (tsc_immediate_entry_t){ fn, env, id, false, true };
    return id;
}

void tsc_clear_immediate(double id) {
    if (id <= 0.0) return;
    for (size_t i = 0; i < g_immediate_len; i++) {
        if (g_immediate_queue[i].id == id) {
            g_immediate_queue[i].canceled = true;
            g_immediate_queue[i].fn = NULL;
            g_immediate_queue[i].env = NULL;
            return;
        }
    }
}

void tsc_unref_immediate(double id) {
    for (size_t index = 0; index < g_immediate_len; ++index)
        if (g_immediate_queue[index].id == id) {
            g_immediate_queue[index].referenced = false;
            return;
        }
}

static bool tsc_has_active_immediate(void) {
    for (size_t index = 0; index < g_immediate_len; ++index)
        if (!g_immediate_queue[index].canceled && g_immediate_queue[index].referenced && g_immediate_queue[index].fn)
            return true;
    return false;
}

void tsc_drain_immediates(void) {
    size_t count = g_immediate_len;
    size_t idx = 0;
    while (idx < count) {
        tsc_immediate_entry_t entry = g_immediate_queue[idx];
        g_immediate_queue[idx++] = (tsc_immediate_entry_t){0};
        if (!entry.canceled && entry.fn) {
            entry.fn(entry.env);
            tsc_job_checkpoint();
        }
        tsc_drain_microtasks_and_next_ticks();
    }
    size_t previous_len = g_immediate_len;
    size_t remaining = previous_len - count;
    if (remaining) {
        memmove(g_immediate_queue, g_immediate_queue + count, remaining * sizeof(tsc_immediate_entry_t));
    }
    if (previous_len > remaining)
        memset(g_immediate_queue + remaining, 0, (previous_len - remaining) * sizeof(tsc_immediate_entry_t));
    g_immediate_len = remaining;
}

static double tsc_now_ms(void) {
    return tsc_process_uptime() * 1000.0;
}

/* Timer clock, as in libuv: whole milliseconds cached at the start of each
 * timer phase. Every timer created before the next refresh starts from the
 * same instant, so equal deadlines fall back to creation order instead of
 * sub-millisecond scheduling jitter. */
static void tsc_timer_now_refresh(void) {
    g_timer_now = floor(tsc_now_ms());
    g_timer_now_set = true;
}
static double tsc_timer_now(void) {
    if (!g_timer_now_set) tsc_timer_now_refresh();
    return g_timer_now;
}

static double tsc_timer_delay_ms(double delay) {
    if (isnan(delay) || delay < 0.0) return 0.0;
    if (isinf(delay) || delay > 2147483647.0) return 1.0;
    return delay;
}

static bool tsc_timeout_ready(const tsc_timeout_entry_t* entry, double now_ms) {
    return entry->trigger_ms <= now_ms;
}

static double tsc_make_timeout(tsc_timeout_fn_t fn, void* env, double delay,bool raw) {
    if (!fn) return 0.0;
#ifdef TSC_THREADS
    if (!tsc_is_main_thread() && !tsc_agent_owns_jobs()) {
        tsc_cross_entry_t entry = {0};
        entry.kind = raw?TSC_CROSS_RAW_TIMEOUT:TSC_CROSS_TIMEOUT;
        entry.value = tsc_value_undefined();
        entry.fn = fn;
        entry.env = env;
        entry.delay = delay;
        tsc_cross_post(entry);
        return 0.0;
    }
#endif
    if (g_timeout_len == g_timeout_cap) {
        size_t next = g_timeout_cap ? g_timeout_cap * 2 : 8;
        tsc_timeout_entry_t* entries = (tsc_timeout_entry_t*)TSC_GC_REALLOC(g_timeout_queue, tsc_alloc_size((size_t)(next), sizeof(tsc_timeout_entry_t)));
        if (!entries) tsc_panic("setTimeout: out of memory");
        g_timeout_queue = entries;
        g_timeout_cap = next;
    }
    double id = g_next_timer_id++;
    double delay_ms = raw?delay:tsc_timer_delay_ms(delay);
    /* Raw timers carry exact runtime deadlines (Atomics waiters): they start
     * from the live clock so a waiter never resolves before its timeout. */
    g_timeout_queue[g_timeout_len++] = (tsc_timeout_entry_t){ fn, env, id, false, false, !raw, delay_ms, (raw ? tsc_now_ms() : tsc_timer_now()) + delay_ms };
    return id;
}

double tsc_set_timeout(tsc_timeout_fn_t fn,void* env,double delay){return tsc_make_timeout(fn,env,delay,false);}
double tsc_set_timeout_unbounded(tsc_timeout_fn_t fn,void* env,double delay){return tsc_make_timeout(fn,env,delay,true);}

double tsc_set_interval(tsc_timeout_fn_t fn, void* env, double delay) {
    if (!fn) return 0.0;
    if (g_timeout_len == g_timeout_cap) {
        size_t next = g_timeout_cap ? g_timeout_cap * 2 : 8;
        tsc_timeout_entry_t* entries = (tsc_timeout_entry_t*)TSC_GC_REALLOC(g_timeout_queue, tsc_alloc_size((size_t)(next), sizeof(tsc_timeout_entry_t)));
        if (!entries) tsc_panic("setInterval: out of memory");
        g_timeout_queue = entries;
        g_timeout_cap = next;
    }
    double id = g_next_timer_id++;
    double delay_ms = tsc_timer_delay_ms(delay);
    g_timeout_queue[g_timeout_len++] = (tsc_timeout_entry_t){ fn, env, id, false, true, true, delay_ms, tsc_timer_now() + delay_ms };
    return id;
}

void tsc_clear_timeout(double id) {
    if (id <= 0.0) return;
    for (size_t i = 0; i < g_timeout_len; i++) {
        if (g_timeout_queue[i].id == id) {
            g_timeout_queue[i].canceled = true;
        }
    }
}

static void tsc_set_timeout_refed(double id, bool refed) {
    if (id <= 0.0) return;
    for (size_t i = 0; i < g_timeout_len; i++) {
        if (g_timeout_queue[i].id == id && !g_timeout_queue[i].canceled) {
            g_timeout_queue[i].refed = refed;
        }
    }
}

void tsc_ref_timeout(double id) {
    tsc_set_timeout_refed(id, true);
}

void tsc_unref_timeout(double id) {
    tsc_set_timeout_refed(id, false);
}

static void tsc_append_interval(const tsc_timeout_entry_t* entry) {
    if (g_timeout_len == g_timeout_cap) {
        size_t next = g_timeout_cap ? g_timeout_cap * 2 : 8;
        tsc_timeout_entry_t* entries = (tsc_timeout_entry_t*)TSC_GC_REALLOC(g_timeout_queue, tsc_alloc_size((size_t)(next), sizeof(tsc_timeout_entry_t)));
        if (!entries) tsc_panic("setInterval reschedule: out of memory");
        g_timeout_queue = entries;
        g_timeout_cap = next;
    }
    g_timeout_queue[g_timeout_len++] = (tsc_timeout_entry_t){
        entry->fn, entry->env, entry->id, false, true, entry->refed,
        entry->delay_ms, tsc_timer_now() + entry->delay_ms
    };
}

void tsc_drain_timeouts(void) {
    size_t count = g_timeout_len;
    tsc_timer_now_refresh();
    double now_ms = g_timer_now;
    /* Timers due at the start of this phase run by (deadline, creation id). */
    size_t ready_len = 0;
    size_t* ready = count ? (size_t*)TSC_GC_MALLOC_ATOMIC(tsc_alloc_size(count, sizeof(size_t))) : NULL;
    for (size_t i = 0; i < count; i++) {
        const tsc_timeout_entry_t* entry = &g_timeout_queue[i];
        if (entry->canceled || !entry->fn || !tsc_timeout_ready(entry, now_ms)) continue;
        size_t at = ready_len++;
        while (at > 0) {
            const tsc_timeout_entry_t* prior = &g_timeout_queue[ready[at - 1]];
            if (prior->trigger_ms < entry->trigger_ms || (prior->trigger_ms == entry->trigger_ms && prior->id <= entry->id)) break;
            ready[at] = ready[at - 1];
            at--;
        }
        ready[at] = i;
    }
    for (size_t r = 0; r < ready_len; r++) {
        size_t idx = ready[r];
        tsc_timeout_entry_t entry = g_timeout_queue[idx];
        if (g_timeout_queue[idx].canceled || !entry.fn) continue;
        entry.fn(entry.env);
        tsc_job_checkpoint();
        if (entry.is_interval && !g_timeout_queue[idx].canceled) {
            entry.refed = g_timeout_queue[idx].refed;
            tsc_append_interval(&entry);
        }
        g_timeout_queue[idx].canceled = true;
        tsc_drain_microtasks_and_next_ticks();
    }
    tsc_drain_microtasks_and_next_ticks();

    /* Zero-delay intervals that were rescheduled during this phase are due
     * before immediates get a turn. One-shot timers stay deferred so nested
     * setTimeout callbacks retain their existing phase ordering. */
    size_t interval_idx = count;
    while (interval_idx < g_timeout_len) {
        size_t current_idx = interval_idx++;
        tsc_timeout_entry_t entry = g_timeout_queue[current_idx];
        if (g_timeout_queue[current_idx].canceled || !entry.fn || !entry.is_interval ||
            !tsc_timeout_ready(&entry, g_timer_now)) {
            continue;
        }
        entry.fn(entry.env);
        tsc_job_checkpoint();
        if (!g_timeout_queue[current_idx].canceled) {
            entry.refed = g_timeout_queue[current_idx].refed;
            tsc_append_interval(&entry);
        }
        g_timeout_queue[current_idx].canceled = true;
        tsc_drain_microtasks_and_next_ticks();
    }

    size_t live = 0;
    for (size_t i = 0; i < g_timeout_len; i++) {
        if (!g_timeout_queue[i].canceled) {
            g_timeout_queue[live++] = g_timeout_queue[i];
        }
    }
    if(g_timeout_len>live)memset(g_timeout_queue+live,0,(g_timeout_len-live)*sizeof(*g_timeout_queue));
    g_timeout_len = live;
}

static bool tsc_has_ready_timeout(void) {
    double now_ms = floor(tsc_now_ms());
    for (size_t i = 0; i < g_timeout_len; i++) {
        if (!g_timeout_queue[i].canceled && g_timeout_queue[i].fn && tsc_timeout_ready(&g_timeout_queue[i], now_ms)) {
            return true;
        }
    }
    return false;
}

static bool tsc_has_active_timeout(void) {
    for (size_t i = 0; i < g_timeout_len; i++) {
        if (!g_timeout_queue[i].canceled && g_timeout_queue[i].fn && g_timeout_queue[i].refed) {
            return true;
        }
    }
    return false;
}

static bool tsc_has_pending_timeout(void){
    for(size_t i=0;i<g_timeout_len;++i)if(!g_timeout_queue[i].canceled&&g_timeout_queue[i].fn)return true;
    return false;
}

static double tsc_next_timeout_delay_ms(void) {
    double now_ms = tsc_now_ms();
    double delay = -1.0;
    for (size_t i = 0; i < g_timeout_len; i++) {
        if (g_timeout_queue[i].canceled || !g_timeout_queue[i].fn) continue;
        double candidate = g_timeout_queue[i].trigger_ms - now_ms;
        if (candidate < 0.0) candidate = 0.0;
        if (delay < 0.0 || candidate < delay) delay = candidate;
    }
#ifdef TSC_HAS_LIBUV
    if(tsc_fs_libuv_pending()&&(delay<0||delay>1))delay=1;
#endif
    return delay;
}

#ifndef TSC_THREADS
static void tsc_sleep_ms(double delay_ms) {
    if (delay_ms <= 0.0) return;
    struct timespec ts;
    ts.tv_sec = (time_t)(delay_ms / 1000.0);
    ts.tv_nsec = (long)((delay_ms - ((double)ts.tv_sec * 1000.0)) * 1000000.0);
    nanosleep(&ts, NULL);
}
#endif

#ifdef TSC_THREADS
/* Wait until a worker posts cross-thread work or the next timer is due. */
static void tsc_loop_idle_wait(double delay_ms) {
    if(delay_ms>5000)delay_ms=5000;
    size_t depth=tsc_runtime_suspend();
    pthread_mutex_lock(&g_loop_mutex);
    if ((tsc_agent_owns_jobs()||g_cross_len == 0) && !tsc_atomics_has_completions() && (!tsc_agent_owns_jobs()||delay_ms>=0||agent_held())) {
        if (delay_ms < 0.0) {
            pthread_cond_wait(&g_loop_cond, &g_loop_mutex);
        } else if (delay_ms > 0.0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            time_t sec = (time_t)(delay_ms / 1000.0);
            long nsec = (long)((delay_ms - (double)sec * 1000.0) * 1000000.0);
            ts.tv_sec += sec;
            ts.tv_nsec += nsec;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_loop_cond, &g_loop_mutex, &ts);
        }
    }
    pthread_mutex_unlock(&g_loop_mutex);
    tsc_runtime_resume(depth);
}
#endif

static bool tsc_has_referenced_event_source(void) {
    return agent_held() || tsc_has_active_timeout() || tsc_has_active_immediate()
#ifdef TSC_HAS_LIBUV
           || tsc_fs_libuv_pending()
#endif
#ifdef TSC_THREADS
           || tsc_dispatch_pending()
#endif
    ;
}

void tsc_run_event_loop(void) {
    tsc_job_checkpoint();
    while (g_next_tick_len > 0 || g_microtask_len > 0 || tsc_has_referenced_event_source()) {
#ifdef TSC_THREADS
        tsc_drain_cross_queue();
#endif
        tsc_drain_microtasks_and_next_ticks();
        if (!tsc_has_referenced_event_source()) break;
        if (tsc_has_ready_timeout()) {
            tsc_drain_timeouts();
            tsc_drain_microtasks_and_next_ticks();
        }
#ifdef TSC_HAS_LIBUV
        /* Give libuv filesystem completions a turn before immediates. With no
         * runtime timer pending, UV_RUN_ONCE may wait for the completion; this
         * preserves the existing ordering for a queued read while still
         * allowing a timer to make progress through UV_RUN_NOWAIT. */
        if (tsc_fs_libuv_pending()) {
            if (!tsc_has_pending_timeout()) {
                while (tsc_fs_libuv_pending()) {
                    tsc_fs_libuv_run_once(true);
                    tsc_drain_microtasks_and_next_ticks();
                }
            } else {
                tsc_fs_libuv_run_once(false);
                tsc_drain_microtasks_and_next_ticks();
            }
        }
#endif
        if (g_immediate_len > 0) {
            tsc_drain_immediates();
            tsc_drain_microtasks_and_next_ticks();
        }
        if (g_next_tick_len == 0 && g_microtask_len == 0 && g_immediate_len == 0) {
#ifdef TSC_HAS_LIBUV
            if (tsc_fs_libuv_pending()) {
                if (!tsc_has_pending_timeout()) {
                    while (tsc_fs_libuv_pending()) {
                        tsc_fs_libuv_run_once(true);
                        tsc_drain_microtasks_and_next_ticks();
                    }
                    continue;
                }
                tsc_fs_libuv_run_once(false);
                tsc_drain_microtasks_and_next_ticks();
                if (tsc_fs_libuv_pending()) {
#ifdef TSC_THREADS
                    tsc_loop_idle_wait(1.0);
#else
                    tsc_sleep_ms(1.0);
#endif
                }
            }
#endif
#ifdef TSC_THREADS
            if (agent_held() || tsc_dispatch_pending() || tsc_has_pending_timeout()) {
                tsc_loop_idle_wait(tsc_has_pending_timeout() ? tsc_next_timeout_delay_ms() : -1.0);
            }
#else
            if (tsc_has_pending_timeout()) {
                tsc_atomics_idle_wait(tsc_next_timeout_delay_ms());
            }
#endif
        }
    }
}

/* ---------------- exceptions ---------------- */

/* Every ordinary function entry pushes an activation, so the native stack
 * depth is checked here: a call that would run into the thread's guard
 * region throws RangeError instead of faulting. The limit is the thread's
 * stack floor plus a margin for the deepest generated frame plus the
 * unwinding runtime. */
static __thread char* g_stack_floor_limit;
static __thread char* g_stack_high;
static __thread bool g_stack_floor_known;
#define TSC_STACK_RESERVE (1024u * 1024u)
static void stack_floor_resolve(void) {
    g_stack_floor_known = true;
    g_stack_floor_limit = NULL;
    pthread_attr_t attributes;
    if (pthread_getattr_np(pthread_self(), &attributes) != 0) return;
    void* address = NULL;
    size_t size = 0;
    if (pthread_attr_getstack(&attributes, &address, &size) == 0 && address && size > 2 * TSC_STACK_RESERVE)
        g_stack_floor_limit = (char*)address + TSC_STACK_RESERVE;
    if (address && size) g_stack_high = (char*)address + size;
    pthread_attr_destroy(&attributes);
}

#ifndef TSC_NO_GC
/* The conservative stack scan recognises raw pointers only, so a NaN-boxed
 * value held in a register or stack slot across an allocation (a call result
 * passed beside an allocating argument, a runtime local such as a freshly
 * created function) would not keep its target alive. With the world stopped
 * the collecting thread's own stack, registers spilled, is walked once more
 * and every boxed word is decoded and marked. Every other thread that runs
 * program code (it took the runtime lock: a Test262 agent, a thread parked in
 * Atomics.wait, agent.start or receiveBroadcast while another thread
 * allocates) is walked the same way from the stack pointer the collector
 * captured when it stopped that thread (its registers are saved below that
 * point by the suspend handler) up to the thread's stack top; without it a
 * value such a thread holds only boxed was reclaimed and later called through
 * reused memory. */
static GC_push_other_roots_proc g_previous_push_other_roots;
static void push_boxed_words(char* low, char* high) {
    void* decoded[256];
    size_t count = 0;
    for (char* cursor = (char*)(((uintptr_t)low + sizeof(tsc_value_t) - 1) & ~(uintptr_t)(sizeof(tsc_value_t) - 1));
         cursor + sizeof(tsc_value_t) <= high; cursor += sizeof(tsc_value_t)) {
        tsc_value_t word;
        memcpy(&word, cursor, sizeof word);
        void* target = value_is_box(word) ? tsc_value_gc_root(word) : NULL;
        if (!target) continue;
        decoded[count++] = target;
        if (count == sizeof decoded / sizeof decoded[0]) { GC_push_all_eager(decoded, decoded + count); count = 0; }
    }
    if (count) GC_push_all_eager(decoded, decoded + count);
}
static void GC_CALLBACK push_boxed_stack(void) {
    if (g_previous_push_other_roots) g_previous_push_other_roots();
    if (!g_stack_high) return;
    jmp_buf registers;
    (void)setjmp(registers);
    char* low = (char*)&registers;
    if (low < g_stack_high) push_boxed_words(low, g_stack_high);
}
#ifdef TSC_THREADS
/* Registered program threads by pthread identity. Entries change only under
 * the collector's lock, which the stack corrector also holds, so the table
 * is read consistently with the world stopped; a thread's entry is released
 * by a key destructor when it exits, before its identity can be reused. */
typedef struct {pthread_t thread;char* high;bool used;} boxed_stack_thread_t;
static boxed_stack_thread_t* g_boxed_threads;
static size_t g_boxed_thread_count,g_boxed_thread_capacity;
static pthread_key_t g_boxed_thread_key;
static pthread_once_t g_boxed_thread_once=PTHREAD_ONCE_INIT;
static bool g_boxed_thread_key_ready,g_boxed_corrector_installed;
static _Thread_local bool g_boxed_thread_registered;
static GC_sp_corrector_proc g_previous_sp_corrector;
static void* GC_CALLBACK boxed_thread_add_locked(void* high) {
    boxed_stack_thread_t entry={pthread_self(),(char*)high,true};
    for (size_t i = 0; i < g_boxed_thread_count; i++)
        if (!g_boxed_threads[i].used) { g_boxed_threads[i] = entry; return high; }
    if (g_boxed_thread_count == g_boxed_thread_capacity) {
        size_t next = g_boxed_thread_capacity ? g_boxed_thread_capacity * 2 : 8;
        boxed_stack_thread_t* threads = (boxed_stack_thread_t*)realloc(g_boxed_threads, next * sizeof(*threads));
        if (!threads) return NULL;
        g_boxed_threads = threads;
        g_boxed_thread_capacity = next;
    }
    g_boxed_threads[g_boxed_thread_count++] = entry;
    return high;
}
static void* GC_CALLBACK boxed_thread_remove_locked(void* unused) {
    (void)unused;
    pthread_t self = pthread_self();
    for (size_t i = 0; i < g_boxed_thread_count; i++)
        if (g_boxed_threads[i].used && pthread_equal(g_boxed_threads[i].thread, self)) g_boxed_threads[i].used = false;
    return NULL;
}
static void boxed_thread_exit(void* value) { (void)value; (void)GC_call_with_alloc_lock(boxed_thread_remove_locked, NULL); }
static void boxed_thread_key_create(void) { g_boxed_thread_key_ready = pthread_key_create(&g_boxed_thread_key, boxed_thread_exit) == 0; }
static void GC_CALLBACK boxed_stack_sp_corrector(void** sp, void* id) {
    if (g_previous_sp_corrector) g_previous_sp_corrector(sp, id);
    pthread_t thread = (pthread_t)(uintptr_t)id;
    for (size_t i = 0; i < g_boxed_thread_count; i++) {
        boxed_stack_thread_t* entry = &g_boxed_threads[i];
        if (!entry->used || !pthread_equal(entry->thread, thread)) continue;
        char* low = (char*)*sp;
        if (low && low < entry->high) push_boxed_words(low, entry->high);
        return;
    }
}
/* Fails closed: a second thread whose stack the collector cannot decode
 * must not run program code beside the main one. The main thread alone is
 * the collecting thread whenever it allocates, so it needs no entry then. */
static void boxed_stack_thread_register(void) {
    if (g_boxed_thread_registered) return;
    if (!g_stack_floor_known) stack_floor_resolve();
    if (!g_stack_high || !g_boxed_corrector_installed) {
        if (tsc_is_main_thread()) { g_boxed_thread_registered = true; return; }
        tsc_panic("runtime thread stack cannot be scanned for boxed values");
    }
    (void)pthread_once(&g_boxed_thread_once, boxed_thread_key_create);
    if (!g_boxed_thread_key_ready) tsc_panic("runtime thread stack cannot be registered");
    if (!GC_call_with_alloc_lock(boxed_thread_add_locked, g_stack_high)) tsc_panic("runtime thread stack cannot be registered");
    if (pthread_setspecific(g_boxed_thread_key, (void*)1) != 0) {
        (void)GC_call_with_alloc_lock(boxed_thread_remove_locked, NULL);
        tsc_panic("runtime thread stack cannot be registered");
    }
    g_boxed_thread_registered = true;
}
#endif
static void boxed_stack_roots_install(void) {
    if (!g_stack_floor_known) stack_floor_resolve();
    g_previous_push_other_roots = GC_get_push_other_roots();
    GC_set_push_other_roots(push_boxed_stack);
#ifdef TSC_THREADS
    g_previous_sp_corrector = GC_get_sp_corrector();
    GC_set_sp_corrector(boxed_stack_sp_corrector);
    g_boxed_corrector_installed = GC_get_sp_corrector() == boxed_stack_sp_corrector;
    boxed_stack_thread_register();
#endif
}
#endif
void tsc_stack_depth_check(void) {
    if (!g_stack_floor_known) stack_floor_resolve();
    char marker;
    if (g_stack_floor_limit && &marker < g_stack_floor_limit)
        tsc_throw_error(TSC_ERROR_RANGE, tsc_str_from_cstr("Maximum call stack size exceeded"));
}

void tsc_call_activation_push(
    tsc_call_activation_t* activation,
    tsc_array_t* arguments,
    tsc_value_t this_arg,
    tsc_value_t callee
) {
    tsc_stack_depth_check();
    if (!activation) return;
    activation->prev = g_call_activation_top;
    activation->this_arg_gc_root = tsc_value_gc_root(this_arg);
    activation->callee_gc_root = tsc_value_gc_root(callee);
    activation->arguments_object_gc_root = NULL;
    activation->arguments = arguments
        ? arguments
        : tsc_array_new(sizeof(tsc_value_t), 1);
    activation->this_arg = this_arg;
    activation->callee = callee;
    activation->arguments_object = tsc_value_undefined();
    activation->parameter_cells = NULL;
    activation->strict = false;
    activation->arguments_object_initialized = false;
    g_call_activation_top = activation;
}

void tsc_call_activation_pop(tsc_call_activation_t* activation) {
    if (!activation || g_call_activation_top != activation) {
        tsc_panic("ordinary call activation stack mismatch");
    }
    g_call_activation_top = activation->prev;
}

void tsc_call_activation_configure(bool strict, tsc_array_t* parameter_cells) {
    if (!g_call_activation_top) {
        tsc_panic("ordinary function entered without a call activation");
    }
    g_call_activation_top->strict = strict;
    g_call_activation_top->parameter_cells = parameter_cells;
}

tsc_value_t tsc_call_receiver(void) {
    return g_call_activation_top ? g_call_activation_top->this_arg : tsc_value_undefined();
}

tsc_value_t tsc_call_arguments(void) {
    tsc_call_activation_t* activation = g_call_activation_top;
    if (!activation) {
        tsc_throw_error(TSC_ERROR_REFERENCE, tsc_str_from_cstr("arguments is not defined"));
    }
    if (activation->arguments_object_initialized) return activation->arguments_object;
    tsc_array_t* parameter_cells = activation->strict ? NULL : activation->parameter_cells;
    tsc_object_t* object = arguments_object_new(activation->arguments, parameter_cells, activation->callee, !parameter_cells);
    activation->arguments_object_gc_root = object;
    activation->arguments_object = tsc_value_object(object);
    activation->arguments_object_initialized = true;
    return activation->arguments_object;
}

/* The CommonJS module wrapper is only reachable as its arguments object's
 * callee; calling it again would re-enter a module body, so it fails closed. */
static tsc_value_t commonjs_wrapper_reentry(void* env, tsc_value_t receiver, tsc_array_t* actual) {
    (void)env; (void)receiver; (void)actual;
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("a CommonJS module wrapper cannot be called again"));
    return tsc_value_undefined();
}

/* The arguments object of a CommonJS module wrapper (exports, require,
 * module, __filename, __dirname): mapped to the wrapper's parameter cells
 * unless the module body is strict. */
tsc_value_t tsc_commonjs_arguments_object(tsc_array_t* actuals, tsc_array_t* parameter_cells, bool strict) {
    tsc_value_t callee = tsc_value_function_generic_named(commonjs_wrapper_reentry, NULL, 5.0, tsc_str_from_lit("", 0));
    void* volatile callee_root = tsc_value_gc_root(callee); (void)callee_root;
    return tsc_value_object(arguments_object_new(actuals, strict ? NULL : parameter_cells, callee, strict));
}

/* One arguments exotic object: mapped when parameter_cells is given,
 * otherwise unmapped; callee is the restricted accessor or the callee. */
static tsc_object_t* arguments_object_new(tsc_array_t* arguments, tsc_array_t* parameter_cells,
        tsc_value_t callee, bool restricted_callee) {
    tsc_object_t* volatile object = tsc_object_new();
    object->is_arguments = true;
    object->arguments_parameter_cells = parameter_cells;
    if (object->arguments_parameter_cells) {
        for (size_t index = arguments->len; index < object->arguments_parameter_cells->len; index++) {
            TSC_ARR(volatile tsc_value_t*, object->arguments_parameter_cells, index) = NULL;
        }
    }
    for (size_t index = 0; index < arguments->len; index++) {
        tsc_object_define(
            object,
            tsc_str_from_int((int64_t)index),
            TSC_ARR(tsc_value_t, arguments, index),
            true,
            true,
            true
        );
    }
    tsc_object_define(
        object,
        tsc_str_from_lit("length", 6),
        tsc_value_num((double)arguments->len),
        true,
        false,
        true
    );
    if (restricted_callee) {
        tsc_function_identity_t* thrower = ensure_function_intrinsics()->throw_type_error_identity;
        define_restricted_accessor(tsc_value_object(object), tsc_str_from_lit("callee", 6),
            value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)thrower), false);
    } else {
        tsc_object_define(
            object,
            tsc_str_from_lit("callee", 6),
            callee,
            true,
            false,
            true
        );
    }
    tsc_value_define_symbol_property_desc(
        tsc_value_object(object),
        tsc_symbol_iterator(),
        tsc_array_prototype_symbol_value(tsc_symbol_iterator()),
        true,
        true,
        true,
        false,
        true,
        true,
        true
    );
    return object;
}

void tsc_try_push(tsc_try_frame_t* f) {
    f->prev = g_try_top;
    f->realm = tsc_realm_current();
    f->parse_unit = tsc_parse_unit_current();
    f->lexical_environment = tsc_environment_current();
    f->activation_top = g_call_activation_top;
    f->callee_top = tsc_value_callee_checkpoint();
    f->completion = (tsc_throw_completion_t*)TSC_GC_MALLOC(sizeof(tsc_throw_completion_t));
    f->active = true;
    g_try_top = f;
}

void tsc_try_pop(void) {
    if (!g_try_top) return;
    tsc_try_frame_t* frame = g_try_top;
    g_try_top = frame->prev;
    frame->active = false;
}

void tsc_try_cleanup(tsc_try_frame_t* frame) {
    if (!frame || !frame->active) return;
    if (g_try_top == frame) {
        g_try_top = frame->prev;
        frame->active = false;
        return;
    }
    /* Cleanup normally runs in reverse lexical order. Retain a fail-safe
     * unlink for a non-local C edge so no expired stack frame can remain in
     * the exception chain even if a future emitter violates that ordering. */
    for (tsc_try_frame_t* current = g_try_top; current; current = current->prev) {
        if (current->prev != frame) continue;
        current->prev = frame->prev;
        frame->active = false;
        return;
    }
    frame->active = false;
}

_Noreturn void tsc_throw_str(tsc_str_t* message) {
    tsc_throw_value(tsc_value_string(message ? message : tsc_str_from_lit("(unknown error)", 15)));
}

_Noreturn void tsc_throw_value(tsc_value_t value) {
    void* volatile value_gc_root = tsc_value_gc_root(value);
    g_current_throw = (tsc_throw_completion_t){
        .value = value,
        .value_gc_root = value_gc_root,
        .diagnostic = value_is_box(value) && value_tag(value) == TSC_VALUE_TAG_STRING
            ? (tsc_str_t*)value_ptr(value) : NULL,
        .initialized = true,
    };
    if (g_try_top) {
        tsc_try_frame_t* frame = g_try_top;
        // The heap record predates setjmp and retains decoded references even
        // though TLS and NaN-boxed values are invisible to conservative GC.
        *frame->completion = g_current_throw;
        // The landing path owns pop; no language conversion precedes transfer.
        g_call_activation_top = frame->activation_top;
        tsc_value_callee_restore(frame->callee_top);
        (void)tsc_realm_swap(frame->realm);
        (void)tsc_parse_unit_swap(frame->parse_unit);
        (void)tsc_environment_swap(frame->lexical_environment);
        longjmp(frame->jb, 1);
    }
    tsc_str_t* diagnostic = tsc_current_error();
    fputs("Uncaught: ", stderr);
    if (diagnostic) fwrite(diagnostic->data, 1, diagnostic->len, stderr);
    fputc('\n', stderr);
    (void)value_gc_root;
    exit(1);
}

_Noreturn void tsc_rethrow(void) {
    tsc_throw_value(tsc_current_error_value());
}

tsc_str_t* tsc_current_error(void) {
    if (!g_current_throw.initialized) return tsc_str_from_lit("(unknown error)", 15);
    if (g_current_throw.diagnostic) return g_current_throw.diagnostic;
    void* volatile value_gc_root = g_current_throw.value_gc_root;
    tsc_str_t* diagnostic = tsc_value_diagnostic_string(g_current_throw.value);
    (void)value_gc_root;
    return diagnostic;
}

tsc_value_t tsc_current_error_value(void) {
    return g_current_throw.initialized ? g_current_throw.value
        : tsc_value_string(tsc_str_from_lit("(unknown error)", 15));
}

/* Ordinary callback timer owners retain one complete actual-argument vector.
 * The native handle ABI remains numeric; owner objects do not invent another
 * callback calling convention or reinterpret source declaration ownership. */
typedef enum { TIMER_SCHEDULE, TIMER_REPEAT, TIMER_CLEAR } callback_timer_action_t;
typedef enum { TIMER_DELAYED, TIMER_IMMEDIATE, TIMER_MICROTASK } callback_timer_queue_t;
typedef struct {
    const char* name;
    double length;
    callback_timer_action_t action;
    callback_timer_queue_t queue;
    int delay_index, actuals_start;
    bool module_export;
} callback_timer_descriptor_t;
static const callback_timer_descriptor_t callback_timer_operations[] = {
#define TSC_CALLBACK_TIMER_OPERATION(name, operation, length, action, queue, delay, actuals, module_export) {#name, length, TIMER_##action, TIMER_##queue, delay, actuals, module_export},
#include "tsc_callback_timers.def"
#undef TSC_CALLBACK_TIMER_OPERATION
};
typedef struct { tsc_value_t callback; void* callback_root; tsc_array_t* actuals; } callback_timer_capture_t;
static void callback_timer_invoke(void* environment) {
    callback_timer_capture_t* capture = environment;
    (void)tsc_value_apply_function(capture->callback, tsc_value_undefined(), tsc_value_array(capture->actuals));
}
static tsc_value_t callback_timer_apply(void* environment, tsc_value_t receiver, tsc_array_t* args) {
    (void)receiver;
    const callback_timer_descriptor_t* operation = environment;
    size_t count = args ? args->len : 0;
    if (operation->action == TIMER_CLEAR) {
        if (count) {
            double id = tsc_value_to_number(TSC_ARR(tsc_value_t, args, 0));
            if (operation->queue == TIMER_IMMEDIATE) tsc_clear_immediate(id);
            else tsc_clear_timeout(id);
        }
        return tsc_value_undefined();
    }
    tsc_value_t callback = count ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
    if (!tsc_value_is_callable(callback)) tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("timer callback must be callable"));
    callback_timer_capture_t* capture = TSC_GC_MALLOC(sizeof(*capture));
    *capture = (callback_timer_capture_t){callback, tsc_value_gc_root(callback), tsc_array_new(sizeof(tsc_value_t), 1)};
    for (size_t index = (size_t)operation->actuals_start; index < count; ++index)
        tsc_array_push_value(capture->actuals, TSC_ARR(tsc_value_t, args, index));
    double delay = operation->delay_index >= 0 && (size_t)operation->delay_index < count
        ? tsc_value_to_number(TSC_ARR(tsc_value_t, args, operation->delay_index)) : 0.0;
    if (operation->queue == TIMER_MICROTASK) {
        tsc_queue_microtask(callback_timer_invoke, capture);
        return tsc_value_undefined();
    }
    double id = operation->queue == TIMER_IMMEDIATE ? tsc_set_immediate(callback_timer_invoke, capture)
        : operation->action == TIMER_REPEAT ? tsc_set_interval(callback_timer_invoke, capture, delay)
        : tsc_set_timeout(callback_timer_invoke, capture, delay);
    return tsc_value_num(id);
}
typedef struct {
    tsc_value_t functions[TSC_CALLBACK_TIMER_OPERATION_COUNT];
    void* function_roots[TSC_CALLBACK_TIMER_OPERATION_COUNT];
    tsc_object_t* object;
    tsc_object_t* namespace_object;
} callback_timer_realm_t;
static const char callback_timer_realm_key;
static tsc_value_t callback_timer_export_get(void* environment, tsc_value_t receiver) {(void)receiver;return *(tsc_value_t*)environment;}
static callback_timer_realm_t* callback_timer_realm(void) {
    callback_timer_realm_t* state = tsc_realm_state_get(&callback_timer_realm_key);
    if (state) return state;
    state = TSC_GC_MALLOC(sizeof(*state));memset(state, 0, sizeof(*state));tsc_realm_state_set(&callback_timer_realm_key, state);
    state->object = tsc_object_new();state->namespace_object = tsc_module_namespace_new();
    for (size_t index = 0; index < TSC_CALLBACK_TIMER_OPERATION_COUNT; ++index) {
        const callback_timer_descriptor_t* operation = &callback_timer_operations[index];
        tsc_str_t* name = tsc_str_from_cstr(operation->name);
        state->functions[index] = tsc_value_function_named_kind(callback_timer_apply, NULL, (void*)operation, operation->length, name, TSC_FUNCTION_IDENTITY_BUILTIN);
        state->function_roots[index] = tsc_value_gc_root(state->functions[index]);
        if (!operation->module_export) continue;
        (void)tsc_object_set(state->object, name, state->functions[index]);
        (void)tsc_object_define_accessor(state->namespace_object, name, callback_timer_export_get, &state->functions[index], true, NULL, NULL, false, true, true, false, true);
    }
    tsc_value_t* exports = TSC_GC_MALLOC(sizeof(*exports));*exports = tsc_value_object(state->object);
    (void)tsc_object_define_accessor(state->namespace_object, tsc_str_from_lit("default", 7), callback_timer_export_get, exports, true, NULL, NULL, false, true, true, false, true);
    tsc_module_namespace_finalize(state->namespace_object);
    return state;
}
tsc_value_t tsc_callback_timer_value(tsc_callback_timer_operation_t operation) {
    if ((unsigned)operation >= TSC_CALLBACK_TIMER_OPERATION_COUNT) tsc_panic("invalid callback timer operation");
    return callback_timer_realm()->functions[operation];
}
tsc_value_t tsc_callback_timers_module_value(bool namespace_object) {
    callback_timer_realm_t* state = callback_timer_realm();return tsc_value_object(namespace_object ? state->namespace_object : state->object);
}

tsc_value_t tsc_callback_timers_export_value(tsc_str_t* name){return tsc_value_get_prop(tsc_callback_timers_module_value(true),name);}

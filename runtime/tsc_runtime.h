#ifndef TSC_RUNTIME_H
#define TSC_RUNTIME_H

#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <gmp.h>

#ifdef TSC_NO_GC
void* tsc_no_gc_malloc_uninit(size_t n);
#  define TSC_GC_TRY_MALLOC(n)         calloc(1, (n))
#  define TSC_GC_TRY_MALLOC_UNINIT(n)  tsc_no_gc_malloc_uninit((n))
#  define TSC_GC_TRY_MALLOC_ATOMIC(n)  malloc((n))
#  define TSC_GC_TRY_REALLOC(p, n)     realloc((p), (n))
#  define TSC_GC_INIT()                ((void)0)
#else
#  if defined(TSC_THREADS) && !defined(GC_THREADS)
#    define GC_THREADS
#  endif
#  include <gc/gc.h>
/* Scanned allocations use a collector kind whose mark procedure decodes
 * NaN-boxed tsc_value_t words, so a value stored in any runtime or emitted
 * structure keeps its target alive without a companion raw-pointer root.
 * Pointer-free (atomic) allocations stay unscanned. */
void* tsc_gc_try_malloc_traced(size_t n);
static inline void* tsc_gc_try_realloc_traced(void* p, size_t n) { return p ? GC_REALLOC(p, n) : tsc_gc_try_malloc_traced(n); }
#  define TSC_GC_TRY_MALLOC(n)         tsc_gc_try_malloc_traced((n))
#  define TSC_GC_TRY_MALLOC_UNINIT(n)  tsc_gc_try_malloc_traced((n))
#  define TSC_GC_TRY_MALLOC_ATOMIC(n)  GC_MALLOC_ATOMIC(n)
#  define TSC_GC_TRY_REALLOC(p, n)     tsc_gc_try_realloc_traced((p), (n))
#  define TSC_GC_INIT()                GC_INIT()
#endif

/* Allocation fails closed: exhaustion or an unrepresentable size terminates
 * the process instead of returning NULL into code that would dereference it.
 * The TSC_GC_TRY_* forms return NULL and are reserved for operations whose
 * specification maps allocation failure to a catchable RangeError. */
_Noreturn void tsc_alloc_failure(size_t n);
static inline void* tsc_alloc_checked(void* p, size_t n) {
    if (__builtin_expect(p == NULL && n != 0, 0)) tsc_alloc_failure(n);
    return p;
}
/* count * size for array allocations, failing closed on size_t overflow. */
static inline size_t tsc_alloc_size(size_t count, size_t size) {
    size_t total;
    if (__builtin_expect(__builtin_mul_overflow(count, size, &total), 0)) tsc_alloc_failure(SIZE_MAX);
    return total;
}
/* Test-only collector stress profile (TSC2C_GC_STRESS=n compiles with
 * -DTSC_GC_STRESS=n): a full collection before every n-th allocation, so a
 * value held only as a NaN-boxed word in a register or stack slot across an
 * allocation is reclaimed deterministically instead of by chance. */
#if defined(TSC_GC_STRESS) && !defined(TSC_NO_GC)
void tsc_gc_stress_tick(void);
#  define TSC_GC_STRESS_TICK() tsc_gc_stress_tick()
#else
#  define TSC_GC_STRESS_TICK() ((void)0)
#endif
/* A generated function whose C text is several megabytes (see
 * src/link/large-functions.ts) is optimized at O1: GCC's O2 is superlinear in
 * one function's size, and such functions are one-time setup code. O1's
 * conditional constant propagation (tree-ccp) is superlinear as well over a
 * function whose exception frames (setjmp) give every call an abnormal edge:
 * a module body with a 1024-term operator tree spent 217 of 228 seconds
 * there, and 11 seconds in all without it. */
#if defined(__GNUC__) && !defined(__clang__)
#  define TSC_LARGE_FUNCTION __attribute__((optimize("O1","no-tree-ccp")))
#else
#  define TSC_LARGE_FUNCTION
#endif
static inline void* tsc_gc_malloc(size_t n) { TSC_GC_STRESS_TICK(); return tsc_alloc_checked(TSC_GC_TRY_MALLOC(n), n); }
static inline void* tsc_gc_malloc_uninit(size_t n) { TSC_GC_STRESS_TICK(); return tsc_alloc_checked(TSC_GC_TRY_MALLOC_UNINIT(n), n); }
static inline void* tsc_gc_malloc_atomic(size_t n) { TSC_GC_STRESS_TICK(); return tsc_alloc_checked(TSC_GC_TRY_MALLOC_ATOMIC(n), n); }
static inline void* tsc_gc_realloc(void* p, size_t n) { TSC_GC_STRESS_TICK(); return tsc_alloc_checked(TSC_GC_TRY_REALLOC(p, n), n); }
#define TSC_GC_MALLOC(n)         tsc_gc_malloc((size_t)(n))
/* Zeroed GC allocation whose NaN-boxed tsc_value_t words are traced as
 * pointers, for emitted environments, states and cells. */
void* tsc_gc_malloc_traced(size_t size);
#define TSC_GC_MALLOC_TRACED(n)  tsc_gc_malloc_traced((size_t)(n))
#define TSC_GC_MALLOC_UNINIT(n)  tsc_gc_malloc_uninit((size_t)(n))
#define TSC_GC_MALLOC_ATOMIC(n)  tsc_gc_malloc_atomic((size_t)(n))
#define TSC_GC_REALLOC(p, n)     tsc_gc_realloc((p), (size_t)(n))

/* TSC_THREADS is defined only for programs that use the optional dispatch
 * API; without it every threading hook compiles to the plain single-threaded
 * operation and the runtime has no pthread/libdispatch dependency. */
#ifdef TSC_THREADS
#  define TSC_TLS _Thread_local
#else
#  define TSC_TLS
#endif

/* Some libc builds don't expose M_PI by default under strict C11. */
#ifndef M_PI
#  define M_PI 3.14159265358979323846
#endif
#ifndef M_E
#  define M_E 2.7182818284590452354
#endif
#ifndef M_LN2
#  define M_LN2 0.69314718055994530942
#endif
#ifndef M_LN10
#  define M_LN10 2.30258509299404568402
#endif
#ifndef M_LOG2E
#  define M_LOG2E 1.4426950408889634074
#endif
#ifndef M_LOG10E
#  define M_LOG10E 0.43429448190325182765
#endif
#ifndef M_SQRT2
#  define M_SQRT2 1.41421356237309504880
#endif
#ifndef M_SQRT1_2
#  define M_SQRT1_2 0.70710678118654752440
#endif

typedef uint64_t tsc_value_t;
typedef struct tsc_realm tsc_realm_t;
tsc_realm_t* tsc_realm_current(void);
tsc_realm_t* tsc_realm_swap(tsc_realm_t* realm);
/* A finite AOT evaluator reuses code, but each runtime parse has distinct
 * Parse Nodes. Source owners retain this identity independently of Realm. */
typedef struct tsc_parse_unit tsc_parse_unit_t;
tsc_parse_unit_t* tsc_parse_unit_new(void);
tsc_parse_unit_t* tsc_parse_unit_current(void);
tsc_parse_unit_t* tsc_parse_unit_swap(tsc_parse_unit_t* unit);
/* Source functions retain their lexical Environment Record independently of
 * the physical C callback, Realm and runtime parse identity. */
typedef struct tsc_environment tsc_environment_t;
tsc_environment_t* tsc_environment_current(void);
tsc_environment_t* tsc_environment_swap(tsc_environment_t* environment);
tsc_environment_t* tsc_environment_new(tsc_environment_t* parent, bool variable_scope);

/* A continuation may retain a mutable closure binding rather than a value
 * snapshot.  Copying this handle between states preserves both the shared
 * storage identity and the decoded GC root updated by every writer. */
typedef struct tsc_async_cell_ref {
    void* value_cell;
    void** gc_root_cell;
    /* Null for parameters/`var`; lexical bindings point at the canonical TDZ
     * bit shared by the continuation and every captured closure. */
    bool* initialized_cell;
} tsc_async_cell_ref_t;

/* ------------- bootstrap ------------- */
void tsc_bootstrap(int argc, char** argv);
_Noreturn void tsc_panic(const char* msg);

/* ------------- strings (immutable, WTF-8 storage) ------------- */
typedef struct tsc_str {
    /* Byte length of the immutable WTF-8 storage. This is never the
     * ECMAScript String length for non-ASCII input. */
    size_t len;
    const char* data;
    uint64_t hash;
    /* Opaque identity-bearing encoding for an ECMAScript Symbol
     * PropertyKey. Ordinary strings always leave this NULL. */
    struct tsc_symbol* symbol_key;
    /* Zero means not yet derived; otherwise stores the immutable UTF-16
     * code-unit length plus one. Keeping the storage byte count separate
     * prevents host codecs from being confused with ECMAScript indexing. */
    size_t utf16_len_plus_one;
    /* Lazily published immutable canonical code-unit collection. The cache
     * record owns its length and trailing uint16_t storage so one atomic
     * pointer publication makes the entire projection visible. */
    const struct tsc_utf16_storage* utf16_cache;
} tsc_str_t;
struct tsc_array; /* fwd */

tsc_str_t* tsc_str_from_lit(const char* data, size_t len);
tsc_str_t* tsc_str_from_cstr(const char* s);
/* Eval source families (src/eval-source-family.ts). A pattern is the
 * family's code units with -1 at each hole; domains are, per hole, a pair
 * count followed by that many inclusive (low, high) code-unit ranges. On a
 * match the member's hole units and member index (mixed radix, the last hole
 * fastest) are written. A class table is rows of (low, high, class) member
 * ranges sorted by low; the result is -1 outside every row. */
bool tsc_eval_family_member(const tsc_str_t* source, const int32_t* pattern, size_t length,
                            const uint32_t* domains, uint16_t* units, uint32_t* member);
int64_t tsc_eval_family_class(uint32_t member, const uint32_t* classes, size_t rows);
/* Records the evaluated member's hole units in the current parse unit. */
void tsc_eval_family_enter(const uint16_t* units, size_t count);
/* Text of code units (>= 0) and hole references (-(hole + 1)) read from the
 * current parse unit. */
tsc_str_t* tsc_eval_family_text(const int32_t* pieces, size_t count);

/* ------------- embedded Node bridge ------------- */
tsc_value_t tsc_node_eval(tsc_str_t* source);
tsc_value_t tsc_node_function_source(int kind, tsc_str_t* parameters, tsc_str_t* body);
tsc_value_t tsc_node_native_addon(tsc_str_t* resolved_path);
tsc_value_t tsc_builtin_eval(void* env, tsc_value_t this_arg, struct tsc_array* args);
tsc_value_t tsc_builtin_math(void);
tsc_value_t tsc_builtin_json(void);
tsc_value_t tsc_builtin_reflect(void);

tsc_str_t* tsc_str_concat(const tsc_str_t* a, const tsc_str_t* b);
tsc_str_t* tsc_str_concat_n(size_t n, ...);
/* Concatenate one canonical, dynamically sized collection of tsc_str_t*
 * parts with one result allocation. */
tsc_str_t* tsc_str_concat_parts(const struct tsc_array* parts);
tsc_str_t* tsc_str_raw(tsc_value_t template_value, const struct tsc_array* substitutions);

/* ------------- JSON build buffer -------------
 * Single growable byte buffer shared by the iterative JSON serializer.
 */
typedef struct {
    char* data;
    size_t len, cap;
} tsc_jsonbuf_t;

void tsc_jsonbuf_init(tsc_jsonbuf_t* b);
void tsc_jsonbuf_reserve(tsc_jsonbuf_t* b, size_t need);
void tsc_jsonbuf_append(tsc_jsonbuf_t* b, const char* p, size_t n);
void tsc_jsonbuf_byte(tsc_jsonbuf_t* b, char c);
void tsc_jsonbuf_num(tsc_jsonbuf_t* b, double n);
void tsc_jsonbuf_int(tsc_jsonbuf_t* b, int64_t n);
void tsc_jsonbuf_bool(tsc_jsonbuf_t* b, bool v);
void tsc_jsonbuf_str(tsc_jsonbuf_t* b, const tsc_str_t* s);
tsc_str_t* tsc_jsonbuf_finish(tsc_jsonbuf_t* b);
tsc_str_t* tsc_str_from_num(double n);
/* Exact machine-integer formatting for internal indices and counters.
 * Observable ECMAScript Number values use tsc_str_from_num. */
tsc_str_t* tsc_str_from_int(int64_t n);
tsc_str_t* tsc_str_from_num_radix(double n, double radix);
tsc_str_t* tsc_str_from_num_fixed(double n, double fraction_digits);
tsc_str_t* tsc_str_from_num_exponential(double n, double fraction_digits, bool has_digits);
tsc_str_t* tsc_str_from_num_precision(double n, double precision, bool has_precision);
tsc_str_t* tsc_str_from_bool(bool b);
tsc_str_t* tsc_str_from_char_code_values(const struct tsc_array* values);
tsc_str_t* tsc_str_from_code_point_values(const struct tsc_array* values);
bool tsc_str_eq(const tsc_str_t* a, const tsc_str_t* b);
int tsc_str_cmp(const tsc_str_t* a, const tsc_str_t* b);
uint64_t tsc_str_semantic_hash(const tsc_str_t* s);
double tsc_str_locale_compare(const tsc_str_t* a, const tsc_str_t* b);
size_t tsc_str_utf16_length(const tsc_str_t* s);
double tsc_str_length(const tsc_str_t* s);

tsc_str_t* tsc_str_char_at(const tsc_str_t* s, double idx);
tsc_str_t* tsc_str_at(const tsc_str_t* s, double idx);
double tsc_str_char_code_at(const tsc_str_t* s, double idx);
double tsc_str_code_point_at(const tsc_str_t* s, double idx);
bool tsc_str_is_well_formed(const tsc_str_t* s);
tsc_str_t* tsc_str_to_well_formed(const tsc_str_t* s);
double tsc_str_index_of(const tsc_str_t* h, const tsc_str_t* n, double position);
double tsc_str_last_index_of(const tsc_str_t* h, const tsc_str_t* n, double position);
bool tsc_str_includes(const tsc_str_t* h, const tsc_str_t* n, double position);
bool tsc_str_starts_with(const tsc_str_t* s, const tsc_str_t* p, double position);
bool tsc_str_ends_with(const tsc_str_t* s, const tsc_str_t* p, double end_position);
tsc_str_t* tsc_str_slice(const tsc_str_t* s, double start, double end);
tsc_str_t* tsc_str_encode_uri(const tsc_str_t* s);
tsc_str_t* tsc_str_encode_uri_component(const tsc_str_t* s);
tsc_str_t* tsc_str_decode_uri(const tsc_str_t* s);
tsc_str_t* tsc_str_decode_uri_component(const tsc_str_t* s);
tsc_str_t* tsc_str_substring(const tsc_str_t* s, double start, double end);
tsc_str_t* tsc_str_substr(const tsc_str_t* s, double start, double length);
tsc_str_t* tsc_str_to_upper(const tsc_str_t* s);
tsc_str_t* tsc_str_to_lower(const tsc_str_t* s);
tsc_str_t* tsc_str_normalize(const tsc_str_t* s, const tsc_str_t* form);
tsc_str_t* tsc_str_trim(const tsc_str_t* s);
tsc_str_t* tsc_str_trim_start(const tsc_str_t* s);
tsc_str_t* tsc_str_trim_end(const tsc_str_t* s);
tsc_str_t* tsc_str_repeat(const tsc_str_t* s, double n);
tsc_str_t* tsc_str_pad_start(const tsc_str_t* s, double target, const tsc_str_t* pad);
tsc_str_t* tsc_str_pad_end(const tsc_str_t* s, double target, const tsc_str_t* pad);
tsc_str_t* tsc_str_replace(const tsc_str_t* s, const tsc_str_t* search, const tsc_str_t* repl);
tsc_str_t* tsc_str_replace_all(const tsc_str_t* s, const tsc_str_t* search, const tsc_str_t* repl);

struct tsc_buffer; /* fwd */
struct tsc_map;
struct tsc_set;
struct tsc_date;
struct tsc_regexp;
struct tsc_error;
struct tsc_array* tsc_str_split(const tsc_str_t* s, const tsc_str_t* sep);
struct tsc_array* tsc_str_split_limit(const tsc_str_t* s, const tsc_str_t* sep, uint32_t limit);
struct tsc_array* tsc_str_split_limit_num(const tsc_str_t* s, const tsc_str_t* sep, double limit);
struct tsc_array* tsc_str_chars(const tsc_str_t* s);
struct tsc_array* tsc_str_code_units(const tsc_str_t* s);

/* ------------- Symbol ------------- */
typedef struct tsc_symbol {
    uint64_t id;
    tsc_str_t* description;
    tsc_str_t* global_key;
    tsc_str_t* property_key;
} tsc_symbol_t;

tsc_symbol_t* tsc_symbol_new(const tsc_str_t* description);
tsc_symbol_t* tsc_symbol_for(const tsc_str_t* key);
tsc_str_t* tsc_symbol_key_for(const tsc_symbol_t* sym);
tsc_str_t* tsc_symbol_property_key(tsc_symbol_t* sym);
tsc_symbol_t* tsc_property_key_symbol(const tsc_str_t* key);
typedef enum {
    TSC_WELL_KNOWN_SYMBOL_ASYNC_ITERATOR,
    TSC_WELL_KNOWN_SYMBOL_ASYNC_DISPOSE,
    TSC_WELL_KNOWN_SYMBOL_DISPOSE,
    TSC_WELL_KNOWN_SYMBOL_HAS_INSTANCE,
    TSC_WELL_KNOWN_SYMBOL_IS_CONCAT_SPREADABLE,
    TSC_WELL_KNOWN_SYMBOL_ITERATOR,
    TSC_WELL_KNOWN_SYMBOL_MATCH,
    TSC_WELL_KNOWN_SYMBOL_MATCH_ALL,
    TSC_WELL_KNOWN_SYMBOL_REPLACE,
    TSC_WELL_KNOWN_SYMBOL_SEARCH,
    TSC_WELL_KNOWN_SYMBOL_SPECIES,
    TSC_WELL_KNOWN_SYMBOL_SPLIT,
    TSC_WELL_KNOWN_SYMBOL_TO_PRIMITIVE,
    TSC_WELL_KNOWN_SYMBOL_TO_STRING_TAG,
    TSC_WELL_KNOWN_SYMBOL_UNSCOPABLES,
    TSC_WELL_KNOWN_SYMBOL_COUNT,
} tsc_well_known_symbol_kind_t;
typedef struct {
    const char* property_name;
    size_t property_name_len;
    const char* description;
    size_t description_len;
    const char* internal_key;
    size_t internal_key_len;
} tsc_well_known_symbol_descriptor_t;
const tsc_well_known_symbol_descriptor_t* tsc_symbol_well_known_descriptor(tsc_well_known_symbol_kind_t kind);
tsc_symbol_t* tsc_symbol_well_known(tsc_well_known_symbol_kind_t kind);
tsc_symbol_t* tsc_symbol_iterator(void);
tsc_symbol_t* tsc_symbol_async_iterator(void);
tsc_symbol_t* tsc_symbol_async_dispose(void);
tsc_symbol_t* tsc_symbol_dispose(void);
tsc_symbol_t* tsc_symbol_has_instance(void);
tsc_symbol_t* tsc_symbol_unscopables(void);
tsc_symbol_t* tsc_symbol_is_concat_spreadable(void);
tsc_symbol_t* tsc_symbol_match(void);
tsc_symbol_t* tsc_symbol_match_all(void);
tsc_symbol_t* tsc_symbol_replace(void);
tsc_symbol_t* tsc_symbol_search(void);
tsc_symbol_t* tsc_symbol_split(void);
tsc_symbol_t* tsc_symbol_to_primitive(void);
tsc_symbol_t* tsc_symbol_to_string_tag(void);
tsc_symbol_t* tsc_symbol_species(void);
tsc_str_t* tsc_symbol_description(const tsc_symbol_t* sym);
tsc_str_t* tsc_symbol_to_string(const tsc_symbol_t* sym);

/* ------------- WeakRef ------------- */
tsc_value_t tsc_weak_ref_constructor_value(void);
tsc_value_t tsc_weak_ref_prototype_value(void);
tsc_value_t tsc_finalization_registry_constructor_value(void);
tsc_value_t tsc_finalization_registry_prototype_value(void);

/* ------------- numbers ------------- */
/* Number remainder shares binary64 evaluation with typed and boxed callers.
 * fmod preserves the dividend's zero sign and handles non-finite/zero divisors
 * without undefined floating-to-integer conversions or signed overflow. */
static inline double tsc_num_mod(double a, double b) {
    return fmod(a, b);
}
double tsc_parse_float(const tsc_str_t* s);
double tsc_parse_int(const tsc_str_t* s, double radix);
double tsc_string_to_number(const tsc_str_t* s);
double tsc_math_random(void);
double tsc_math_round(double x);
double tsc_number_exponentiate(double base, double exponent);
double tsc_math_sign(double x);
double tsc_math_imul(double a, double b);
double tsc_math_clz32(double x);
/* Direct binary64-to-target ties-to-even rounding through the shared format kernel. */
double tsc_math_fround(double x);
double tsc_math_f16round(double x);

/* ------------- BigInt (GMP-backed) ------------- */
typedef struct tsc_bigint {
    mpz_t value;
} tsc_bigint_t;

tsc_bigint_t* tsc_bigint_from_lit(const char* lit);
tsc_bigint_t* tsc_bigint_from_str(const tsc_str_t* s);
tsc_bigint_t* tsc_bigint_try_from_str(const tsc_str_t* s);
tsc_bigint_t* tsc_bigint_from_num(double n);
tsc_bigint_t* tsc_bigint_from_bool(bool b);
uint64_t tsc_bigint_to_uint64(const tsc_bigint_t* value);
tsc_bigint_t* tsc_bigint_from_uint64(uint64_t bits, bool is_signed);
tsc_bigint_t* tsc_bigint_as_n(const tsc_bigint_t* value, double bits, bool is_signed);
double tsc_bigint_to_number(const tsc_bigint_t* value);
/* Exact integer times 2^binary_scale, rounded once to binary64. */
double tsc_bigint_to_number_scaled(const tsc_bigint_t* value, int binary_scale);
tsc_bigint_t* tsc_bigint_neg(const tsc_bigint_t* a);
tsc_bigint_t* tsc_bigint_add(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_sub(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_mul(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_div(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_mod(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_pow(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_bit_not(const tsc_bigint_t* a);
tsc_bigint_t* tsc_bigint_bit_and(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_bit_or(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_bit_xor(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_shl(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_bigint_t* tsc_bigint_shr(const tsc_bigint_t* a, const tsc_bigint_t* b);
int tsc_bigint_cmp(const tsc_bigint_t* a, const tsc_bigint_t* b);
bool tsc_bigint_eq(const tsc_bigint_t* a, const tsc_bigint_t* b);
tsc_str_t* tsc_bigint_to_string(const tsc_bigint_t* a, double radix);

/* ------------- RegExp (ECMAScript UTF-16 matcher) ------------- */
typedef struct tsc_re_compiled tsc_re_compiled_t;
typedef struct tsc_regexp {
    tsc_re_compiled_t* re;
    struct tsc_object* object;
    tsc_value_t prototype;
    void* prototype_gc_root;
    tsc_str_t* source;
    tsc_str_t* flags;
    tsc_str_t* original_flags;
    bool global;
    bool has_indices;
    bool ignore_case;
    bool multiline;
    bool dot_all;
    bool sticky;
    bool unicode;
    bool unicode_sets;
    bool compiled;
    size_t capture_count;
} tsc_regexp_t;

tsc_regexp_t* tsc_regexp_new(const tsc_str_t* pattern, const tsc_str_t* flags);
tsc_value_t tsc_regexp_constructor_value(void);
tsc_str_t* tsc_regexp_escape(const tsc_str_t* input);
struct tsc_array* tsc_regexp_exec(const tsc_regexp_t* re, const tsc_str_t* s);
bool tsc_regexp_test(const tsc_regexp_t* re, const tsc_str_t* s);
tsc_value_t tsc_regexp_prototype_value(void);

/* ------------- crypto ------------- */
tsc_value_t tsc_crypto_digest_create_value(bool hmac,struct tsc_array* args);
tsc_value_t tsc_crypto_digest_prototype_value(bool hmac);
tsc_value_t tsc_crypto_module_value(bool namespace_import);
tsc_value_t tsc_crypto_export_value(tsc_str_t* name);
struct tsc_buffer* tsc_crypto_random_bytes(double size);
struct tsc_buffer* tsc_crypto_random_fill_sync(struct tsc_buffer* buffer, double offset, double size, bool offset_is_null, bool size_is_null);
tsc_str_t* tsc_crypto_random_uuid(void);
bool tsc_crypto_timing_safe_equal(const struct tsc_buffer* a, const struct tsc_buffer* b);
struct tsc_array* tsc_crypto_get_hashes(void);

struct tsc_buffer* tsc_child_process_exec_sync(const tsc_str_t* command, const tsc_str_t* cwd, const tsc_str_t* input, const struct tsc_array* env, const tsc_str_t* shell, double uid, double gid, double max_buffer, double timeout_ms, int timeout_signal);
struct tsc_buffer* tsc_child_process_exec_file_sync(const tsc_str_t* file, const struct tsc_array* args, const tsc_str_t* cwd, const tsc_str_t* input, const struct tsc_array* env, const tsc_str_t* shell, const tsc_str_t* argv0, double uid, double gid, double max_buffer, double timeout_ms, int timeout_signal);
tsc_value_t tsc_child_process_spawn_sync(const tsc_str_t* file, const struct tsc_array* args, const tsc_str_t* cwd, const tsc_str_t* input, const struct tsc_array* env, const tsc_str_t* shell, const tsc_str_t* argv0, bool pipe_stdin, bool ignore_stdin, bool capture_stdout, bool capture_stderr, bool inherit_stdout, bool inherit_stderr, bool detached, double uid, double gid, double max_buffer, double timeout_ms, int timeout_signal, bool return_utf8);
tsc_value_t tsc_child_process_spawn(const tsc_str_t* file, const struct tsc_array* args, const tsc_str_t* cwd, const struct tsc_array* env, const tsc_str_t* shell, const tsc_str_t* argv0, bool pipe_stdin, bool ignore_stdin, bool pipe_stdout, bool ignore_stdout, bool inherit_stdout, bool pipe_stderr, bool ignore_stderr, bool inherit_stderr, bool detached, double uid, double gid, double timeout_ms, int kill_signal, tsc_value_t abort_signal);
tsc_value_t tsc_child_process_exec_utf8(const tsc_str_t* command, const tsc_str_t* cwd, const struct tsc_array* env, const tsc_str_t* shell, double uid, double gid, double max_buffer, double timeout_ms, int timeout_signal);

/* ------------- URL ------------- */
typedef struct tsc_url {
    struct tsc_object* object;
    struct tsc_url_search_params* search_params;
    tsc_str_t* href;
    tsc_str_t* protocol;
    tsc_str_t* host;
    tsc_str_t* hostname;
    tsc_str_t* username;
    tsc_str_t* password;
    tsc_str_t* port;
    tsc_str_t* pathname;
    tsc_str_t* search;
    tsc_str_t* hash;
    tsc_str_t* origin;
} tsc_url_t;
typedef struct tsc_url_search_param {
    tsc_str_t* name;
    tsc_str_t* value;
} tsc_url_search_param_t;
typedef struct tsc_url_search_params {
    struct tsc_object* object;
    struct tsc_url* owner_url;
    tsc_url_search_param_t* items;
    size_t len;
    size_t cap;
} tsc_url_search_params_t;
tsc_value_t tsc_url_constructor_value(void);
tsc_value_t tsc_url_search_params_constructor_value(void);
tsc_value_t tsc_url_prototype_value(void);
tsc_value_t tsc_url_search_params_prototype_value(void);
tsc_str_t* tsc_url_file_path_value(tsc_value_t value);
tsc_value_t tsc_url_module_value(bool namespace_object);
tsc_value_t tsc_url_module_export_value(tsc_str_t* name);
bool tsc_url_can_parse(const tsc_str_t* input);
bool tsc_url_can_parse_base(const tsc_str_t* input, const tsc_str_t* base);
tsc_url_t* tsc_url_new(const tsc_str_t* input);
tsc_url_t* tsc_url_new_base(const tsc_str_t* input, const tsc_str_t* base);
tsc_str_t* tsc_url_file_path(const tsc_url_t* url);
tsc_str_t* tsc_url_file_url_to_path(const tsc_str_t* input);
tsc_url_t* tsc_url_path_to_file_url(const tsc_str_t* path);
tsc_url_search_params_t* tsc_url_search_params_new(const tsc_str_t* init);
void tsc_url_search_params_append(tsc_url_search_params_t* params, const tsc_str_t* name, const tsc_str_t* value);
void tsc_url_search_params_delete(tsc_url_search_params_t* params, const tsc_str_t* name, const tsc_str_t* value);
tsc_str_t* tsc_url_search_params_get(const tsc_url_search_params_t* params, const tsc_str_t* name);
struct tsc_array* tsc_url_search_params_get_all(const tsc_url_search_params_t* params, const tsc_str_t* name);
bool tsc_url_search_params_has(const tsc_url_search_params_t* params, const tsc_str_t* name, const tsc_str_t* value);
void tsc_url_search_params_set(tsc_url_search_params_t* params, const tsc_str_t* name, const tsc_str_t* value);
tsc_str_t* tsc_url_search_params_to_string(const tsc_url_search_params_t* params);
struct tsc_array* tsc_url_search_params_keys(const tsc_url_search_params_t* params);
struct tsc_array* tsc_url_search_params_values(const tsc_url_search_params_t* params);
struct tsc_array* tsc_url_search_params_entries(const tsc_url_search_params_t* params);
void tsc_url_search_params_sort(tsc_url_search_params_t* params);


/* ------------- Querystring ------------- */
tsc_value_t tsc_querystring_parse(const tsc_str_t* str, tsc_value_t sep_val, tsc_value_t eq_val, tsc_value_t options_val);
tsc_str_t* tsc_querystring_stringify(tsc_value_t obj_val, tsc_value_t sep_val, tsc_value_t eq_val, tsc_value_t options_val);
tsc_str_t* tsc_querystring_escape(const tsc_str_t* str);
tsc_str_t* tsc_querystring_unescape(const tsc_str_t* str);

/* ------------- Date ------------- */
typedef struct tsc_date {
    double ms;
    struct tsc_object* object;
} tsc_date_t;
tsc_date_t* tsc_date_new_now(void);
tsc_date_t* tsc_date_from_ms(double ms);
tsc_date_t* tsc_date_from_value(tsc_value_t value);
double tsc_date_get_time(const tsc_date_t* d);
double tsc_date_set_time(tsc_date_t* d, double ms);
double tsc_date_set_utc_part(tsc_date_t* d, double base_ms, int part, double a, double b, double c, double e, int arg_count);
double tsc_date_local_time(double time);
double tsc_date_set_local_part(tsc_date_t* d, double wall_ms, int part, double a, double b, double c, double e, int arg_count);
double tsc_date_set_legacy_year(tsc_date_t* d, double wall_ms, double year);
double tsc_date_parse(const tsc_str_t* text);
double tsc_date_utc(double year, double month, double day, double hours, double minutes, double seconds, double ms);
double tsc_date_local(double year, double month, double day, double hours, double minutes, double seconds, double ms);
double tsc_date_get_utc_part(const tsc_date_t* d, int part);
double tsc_date_get_local_part(const tsc_date_t* d, int part);
double tsc_date_get_timezone_offset(const tsc_date_t* d);
tsc_str_t* tsc_date_to_iso_string(const tsc_date_t* d);
tsc_value_t tsc_date_to_json(const tsc_date_t* d);
tsc_str_t* tsc_date_to_utc_string(const tsc_date_t* d);
tsc_str_t* tsc_date_to_date_string(const tsc_date_t* d);
tsc_str_t* tsc_date_to_time_string(const tsc_date_t* d);
tsc_str_t* tsc_date_to_locale_string(const tsc_date_t* d);
tsc_str_t* tsc_date_to_locale_date_string(const tsc_date_t* d);
tsc_str_t* tsc_date_to_locale_time_string(const tsc_date_t* d);
tsc_str_t* tsc_date_to_string(const tsc_date_t* d);
tsc_value_t tsc_date_constructor_value(void);

/* ------------- Error ------------- */
typedef enum {
    TSC_ERROR_ERROR,
    TSC_ERROR_TYPE,
    TSC_ERROR_RANGE,
    TSC_ERROR_SYNTAX,
    TSC_ERROR_REFERENCE,
    TSC_ERROR_EVAL,
    TSC_ERROR_URI,
    TSC_ERROR_AGGREGATE,
    TSC_ERROR_SUPPRESSED,
    TSC_ERROR_KIND_COUNT
} tsc_error_kind_t;

typedef enum {
#define TSC_ERROR_VALUE_FIELD(name, property, enumerable) TSC_ERROR_VALUE_FIELD_##name,
#include "tsc_error_values.def"
#undef TSC_ERROR_VALUE_FIELD
    TSC_ERROR_VALUE_FIELD_COUNT
} tsc_error_value_field_t;
typedef struct tsc_error {
    tsc_str_t* name;

#define TSC_ERROR_VALUE_FIELD(name, property, enumerable) tsc_value_t name;void* name##_gc_root;bool name##_present;
#include "tsc_error_values.def"
#undef TSC_ERROR_VALUE_FIELD
    bool is_suppressed;
    struct tsc_object* object;
} tsc_error_t;
void tsc_error_set_value_field(tsc_error_t* error,tsc_error_value_field_t field,tsc_value_t value);
void tsc_error_publish_value_fields(tsc_error_t* error,struct tsc_object* object);
tsc_error_t* tsc_error_new(tsc_str_t* message);
tsc_error_t* tsc_error_new_named(tsc_str_t* name, tsc_str_t* message);
tsc_error_t* tsc_error_new_named_cause(tsc_str_t* name, tsc_str_t* message, tsc_value_t cause);
tsc_error_t* tsc_aggregate_error_new(struct tsc_array* errors, tsc_str_t* message);
tsc_error_t* tsc_aggregate_error_new_cause(struct tsc_array* errors, tsc_str_t* message, tsc_value_t cause);
tsc_error_t* tsc_suppressed_error_new(tsc_value_t error, tsc_value_t suppressed, tsc_str_t* message);
tsc_str_t* tsc_error_to_string(const tsc_error_t* e);
tsc_str_t* tsc_error_diagnostic_string(const tsc_error_t* e);
tsc_value_t tsc_error_constructor_value(tsc_error_kind_t kind);
_Noreturn void tsc_throw_error(tsc_error_kind_t kind, tsc_str_t* message);

/* ------------- Buffer ------------- */
typedef struct tsc_buffer {
    size_t len;
    uint8_t* data;
    struct tsc_object* object;
    uint8_t* data_owner;
} tsc_buffer_t;
typedef struct tsc_array_buffer {
    size_t byte_length;
    size_t max_byte_length;
    uint8_t* data;
    bool detached;
    bool resizable;
    bool shared;
    void* shared_storage;
    struct tsc_object* object;
} tsc_array_buffer_t;
typedef struct tsc_data_view {
    tsc_array_buffer_t* buffer;
    size_t byte_offset;
    size_t byte_length;
    bool length_tracking;
    struct tsc_object* object;
} tsc_data_view_t;
typedef struct { uint8_t* data; size_t length; size_t offset; } tsc_data_view_witness_t;
tsc_data_view_witness_t tsc_data_view_witness(const tsc_data_view_t* view);
tsc_array_buffer_t* tsc_array_buffer_allocate(size_t length, size_t maximum, bool resizable);
tsc_array_buffer_t* tsc_shared_array_buffer_allocate(size_t length, size_t maximum, bool growable);
size_t tsc_array_buffer_length(const tsc_array_buffer_t* buffer);
bool tsc_shared_array_buffer_grow_storage(tsc_array_buffer_t* buffer, size_t length);
uint64_t tsc_array_buffer_read_bits(const tsc_array_buffer_t* buffer, size_t offset, size_t width, bool little);
void tsc_array_buffer_write_bits(tsc_array_buffer_t* buffer, size_t offset, size_t width, bool little, uint64_t raw);
void tsc_array_buffer_copy_bytes(tsc_array_buffer_t* target, size_t target_offset, const tsc_array_buffer_t* source, size_t source_offset, size_t count, bool backwards);
void tsc_array_buffer_check_capacity(size_t maximum);
void tsc_array_buffer_resize_storage(tsc_array_buffer_t* buffer, size_t length);
tsc_value_t tsc_array_buffer_constructor_value(void);
tsc_value_t tsc_array_buffer_prototype_value(void);
tsc_value_t tsc_shared_array_buffer_constructor_value(void);
tsc_value_t tsc_shared_array_buffer_prototype_value(void);
tsc_value_t tsc_atomics_object_value(void);
tsc_array_buffer_t* tsc_array_buffer_new(double byte_length);
double tsc_array_buffer_byte_length(const tsc_array_buffer_t* b);
void tsc_array_buffer_detach(tsc_array_buffer_t* b);
tsc_data_view_t* tsc_data_view_new(tsc_array_buffer_t* buffer, double byte_offset, double byte_length, bool has_byte_length);
tsc_array_buffer_t* tsc_data_view_buffer(const tsc_data_view_t* v);
double tsc_data_view_byte_offset(const tsc_data_view_t* v);
double tsc_data_view_byte_length(const tsc_data_view_t* v);
tsc_buffer_t* tsc_buffer_from_str(const tsc_str_t* input, const tsc_str_t* encoding);
tsc_buffer_t* tsc_buffer_from_value(tsc_value_t input, tsc_value_t encoding);
tsc_buffer_t* tsc_buffer_transcode(const tsc_buffer_t* source, const tsc_str_t* from_enc, const tsc_str_t* to_enc);
tsc_buffer_t* tsc_buffer_from_array(const struct tsc_array* input);
tsc_buffer_t* tsc_buffer_from_buffer(const tsc_buffer_t* input);
tsc_buffer_t* tsc_buffer_alloc(double size, double fill);
tsc_value_t tsc_buffer_static_call(const char* name,const struct tsc_array* arguments);
tsc_value_t tsc_buffer_constructor_value(void);
tsc_str_t* tsc_buffer_to_string(const tsc_buffer_t* b, const tsc_str_t* encoding);
tsc_value_t tsc_buffer_to_json(const tsc_buffer_t* b);
tsc_str_t* tsc_btoa(const tsc_str_t* input);
tsc_str_t* tsc_atob(const tsc_str_t* input);
tsc_buffer_t* tsc_buffer_slice(const tsc_buffer_t* b, double start, double end);
tsc_buffer_t* tsc_buffer_fill(tsc_buffer_t* b, double value, double start, double end);
double tsc_buffer_write(tsc_buffer_t* b, const tsc_str_t* input, double offset, double length, const tsc_str_t* encoding);
double tsc_buffer_copy(const tsc_buffer_t* source, tsc_buffer_t* target, double target_start, double source_start, double source_end);
double tsc_buffer_index_of_byte(const tsc_buffer_t* b, double value, double offset);
double tsc_buffer_last_index_of_byte(const tsc_buffer_t* b, double value, double offset);
double tsc_buffer_index_of_str(const tsc_buffer_t* b, const tsc_str_t* value, double offset);
double tsc_buffer_last_index_of_str(const tsc_buffer_t* b, const tsc_str_t* value, double offset);
double tsc_buffer_index_of_buffer(const tsc_buffer_t* b, const tsc_buffer_t* value, double offset);
double tsc_buffer_last_index_of_buffer(const tsc_buffer_t* b, const tsc_buffer_t* value, double offset);
bool tsc_buffer_equals(const tsc_buffer_t* a, const tsc_buffer_t* b);
double tsc_buffer_compare(const tsc_buffer_t* a, const tsc_buffer_t* b);
double tsc_buffer_compare_ranges(const tsc_buffer_t* source, const tsc_buffer_t* target,
                                 double target_start, double target_end,
                                 double source_start, double source_end);
double tsc_buffer_byte_length_str(const tsc_str_t* input, const tsc_str_t* encoding);
bool tsc_buffer_is_encoding(const tsc_str_t* encoding);
double tsc_buffer_length(const tsc_buffer_t* b);
typedef enum { TSC_BUFFER_UNSIGNED, TSC_BUFFER_SIGNED, TSC_BUFFER_FLOAT } tsc_buffer_number_kind_t;
double tsc_buffer_read_number(const tsc_buffer_t* b, double offset, size_t width, tsc_buffer_number_kind_t kind, bool little_endian);
double tsc_buffer_write_number(tsc_buffer_t* b, double value, double offset, size_t width, tsc_buffer_number_kind_t kind, bool little_endian);
tsc_value_t tsc_buffer_prototype_value(void);
double tsc_buffer_get(const tsc_buffer_t* b, double idx);
double tsc_buffer_read_uint8(const tsc_buffer_t* b, double offset);
double tsc_buffer_write_uint8(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_read_int8(const tsc_buffer_t* b, double offset);
double tsc_buffer_write_int8(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_read_uint16_le(const tsc_buffer_t* b, double offset);
double tsc_buffer_read_uint16_be(const tsc_buffer_t* b, double offset);
double tsc_buffer_write_uint16_le(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_write_uint16_be(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_read_int16_le(const tsc_buffer_t* b, double offset);
double tsc_buffer_read_int16_be(const tsc_buffer_t* b, double offset);
double tsc_buffer_write_int16_le(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_write_int16_be(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_read_uint32_le(const tsc_buffer_t* b, double offset);
double tsc_buffer_read_uint32_be(const tsc_buffer_t* b, double offset);
double tsc_buffer_write_uint32_le(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_write_uint32_be(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_read_int32_le(const tsc_buffer_t* b, double offset);
double tsc_buffer_read_int32_be(const tsc_buffer_t* b, double offset);
double tsc_buffer_write_int32_le(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_write_int32_be(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_read_float_le(const tsc_buffer_t* b, double offset);
double tsc_buffer_read_float_be(const tsc_buffer_t* b, double offset);
double tsc_buffer_write_float_le(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_write_float_be(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_read_double_le(const tsc_buffer_t* b, double offset);
double tsc_buffer_read_double_be(const tsc_buffer_t* b, double offset);
double tsc_buffer_write_double_le(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_write_double_be(tsc_buffer_t* b, double value, double offset);
double tsc_buffer_read_uint_le(const tsc_buffer_t* b, double offset, double byte_len);
double tsc_buffer_read_uint_be(const tsc_buffer_t* b, double offset, double byte_len);
double tsc_buffer_read_int_le(const tsc_buffer_t* b, double offset, double byte_len);
double tsc_buffer_read_int_be(const tsc_buffer_t* b, double offset, double byte_len);
double tsc_buffer_write_uint_le(tsc_buffer_t* b, double value, double offset, double byte_len);
double tsc_buffer_write_uint_be(tsc_buffer_t* b, double value, double offset, double byte_len);
double tsc_buffer_write_int_le(tsc_buffer_t* b, double value, double offset, double byte_len);
double tsc_buffer_write_int_be(tsc_buffer_t* b, double value, double offset, double byte_len);
tsc_buffer_t* tsc_buffer_swap(tsc_buffer_t* b, size_t width);
#define TSC_BUF(b, i) ((b)->data[(size_t)(i)])

/* ------------- TextEncoder / TextDecoder ------------- */
typedef struct tsc_text_encoder {
    struct tsc_object* object;
} tsc_text_encoder_t;

typedef struct tsc_text_decoder {
    struct tsc_object* object;
} tsc_text_decoder_t;

tsc_value_t tsc_text_encoder_constructor_value(void);
tsc_value_t tsc_text_decoder_constructor_value(void);
tsc_value_t tsc_util_module_value(bool namespace_object);
tsc_value_t tsc_util_export_value(tsc_str_t* name);
tsc_value_t tsc_child_process_module_value(bool namespace_object);
tsc_value_t tsc_child_process_export_value(tsc_str_t* name);
tsc_value_t tsc_buffer_module_value(bool namespace_object);
tsc_value_t tsc_buffer_module_export_value(tsc_str_t* name);
tsc_value_t tsc_text_encoder_prototype_value(void);
tsc_value_t tsc_text_decoder_prototype_value(void);
tsc_text_encoder_t* tsc_text_encoder_new(void);
tsc_buffer_t* tsc_text_encoder_encode(const tsc_text_encoder_t* encoder, const tsc_str_t* input);

tsc_text_decoder_t* tsc_text_decoder_new(const tsc_str_t* encoding);
void tsc_text_decoder_require_encoding(const tsc_str_t* encoding);
tsc_str_t* tsc_text_decoder_decode(const tsc_text_decoder_t* decoder, const tsc_buffer_t* input);

/* ------------- JSON ------------- */
tsc_str_t* tsc_json_escape_string(const tsc_str_t* s);  /* adds quotes + escapes */
tsc_str_t* tsc_json_num(double n);  /* JSON-safe number formatting */

typedef struct tsc_object tsc_object_t;

/* ------------- arrays ------------- */
#include "tsc_array_abi.h"

/* One ordinary-call activation owns one canonical, dynamically sized
 * argument collection.  Generated adapters push this record before entering
 * source code, so parameter projection, rest binding, and the `arguments`
 * object never depend on a C arity family. */
typedef struct tsc_call_activation {
    struct tsc_call_activation* prev;
    tsc_array_t* arguments;
    tsc_value_t this_arg;
    tsc_value_t callee;
    tsc_value_t arguments_object;
    void* volatile this_arg_gc_root;
    void* volatile callee_gc_root;
    void* volatile arguments_object_gc_root;
    tsc_array_t* parameter_cells;
    bool strict;
    bool arguments_object_initialized;
} tsc_call_activation_t;

void tsc_call_activation_push(
    tsc_call_activation_t* activation,
    tsc_array_t* arguments,
    tsc_value_t this_arg,
    tsc_value_t callee
);
void tsc_call_activation_pop(tsc_call_activation_t* activation);
void tsc_call_activation_configure(bool strict, tsc_array_t* parameter_cells);
void tsc_stack_depth_check(void);
tsc_value_t tsc_call_receiver(void);
tsc_value_t tsc_call_arguments(void);
tsc_value_t tsc_commonjs_arguments_object(tsc_array_t* actuals, tsc_array_t* parameter_cells, bool strict);
tsc_value_t tsc_value_current_callee(void);
tsc_environment_t* tsc_value_current_constructor_environment(void);
void tsc_value_class_set_heritage(tsc_value_t constructor, tsc_value_t superclass);
tsc_value_t tsc_value_current_home_object(void);
tsc_value_t tsc_value_function_with_home_object(tsc_value_t function, tsc_value_t home_object);
tsc_value_t tsc_value_current_new_target(void);
void* tsc_value_callee_checkpoint(void);
void tsc_value_callee_restore(void* checkpoint);

tsc_array_t* tsc_array_new(size_t elem_size, size_t initial_cap);
tsc_array_t* tsc_array_new_atomic(size_t elem_size, size_t initial_cap);
/* A source Parse Node owns one segment collection. Runtime parses pair this
 * descriptor with their retained parse unit; ordinary source sites use NULL. */
typedef struct {
    const uint16_t* raw;
    size_t raw_length;
    const uint16_t* cooked;
    size_t cooked_length;
    bool cooked_valid;
} tsc_template_segment_t;
typedef struct {
    size_t count;
    const tsc_template_segment_t* segments;
    bool runtime_parse;
} tsc_template_site_t;
tsc_array_t* tsc_template_object(const tsc_template_site_t* site);
void tsc_array_use_value_storage(tsc_array_t* array);
tsc_array_t* tsc_array_set_value_codec(
    tsc_array_t* array,
    tsc_array_box_element_fn box_element,
    tsc_array_unbox_element_fn unbox_element
);
tsc_array_t* tsc_array_require_native_representation(
    tsc_value_t value, size_t element_size,
    tsc_array_box_element_fn box_element,
    tsc_array_unbox_element_fn unbox_element,
    tsc_native_element_kind_t kind, bool fresh_literal
);
tsc_array_t* tsc_array_prototype(void);
tsc_value_t tsc_array_constructor_value(void);
tsc_value_t tsc_array_unscopables_value(void);
tsc_array_t* tsc_array_prototype_own_property_names(void);
tsc_value_t tsc_array_prototype_own_property_descriptor(tsc_str_t* key);
tsc_value_t tsc_array_prototype_own_property_descriptors(void);
tsc_array_t* tsc_array_prototype_symbols(void);
bool tsc_array_prototype_has_symbol(tsc_symbol_t* key);
bool tsc_array_prototype_delete_symbol(tsc_symbol_t* key);
bool tsc_array_prototype_symbol_is_enumerable(tsc_symbol_t* key);
tsc_value_t tsc_array_prototype_symbol_value(tsc_symbol_t* key);
bool tsc_array_prototype_define_symbol_desc(tsc_symbol_t* key, tsc_value_t value, bool has_value, bool writable, bool has_writable, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);
tsc_value_t tsc_array_symbol_iterator_descriptor(void);
tsc_value_t tsc_array_symbol_unscopables_descriptor(void);
tsc_array_t* tsc_array_from_buf(size_t elem_size, const void* src, size_t n);
void tsc_array_reserve(tsc_array_t* a, size_t new_cap);
void tsc_array_push_raw(tsc_array_t* a, const void* elem);
void tsc_array_store_raw(tsc_array_t* a, size_t index, const void* elem);
void tsc_array_unshift_raw(tsc_array_t* a, const void* elem);
tsc_array_t* tsc_array_slice(const tsc_array_t* a, double start, double end);
tsc_array_t* tsc_array_append(tsc_array_t* dst, const tsc_array_t* src);
void tsc_array_append_actual_arguments(tsc_array_t* target, tsc_array_t* source);
double tsc_array_length(const tsc_array_t* a);
bool tsc_array_has_own_key(const tsc_array_t* a, const tsc_str_t* key);
bool tsc_array_property_is_enumerable_key(const tsc_array_t* a, const tsc_str_t* key);
bool tsc_array_index_present(const tsc_array_t* a, size_t index);
tsc_array_t* tsc_array_own_indices(const tsc_array_t* a);
void tsc_array_mark_hole(tsc_array_t* a, size_t index);
void tsc_array_clear_hole(tsc_array_t* a, size_t index);
void tsc_array_clear_holes_from(tsc_array_t* a, size_t index);
bool tsc_array_hole_at(const tsc_array_t* a, size_t index);
void tsc_array_oob(const tsc_array_t* a, double i);

#define TSC_ARR(T, a, i) (((T*)((a)->data))[(size_t)(i)])

/* ------------- dynamic values (NaN-boxed) ------------- */
typedef struct tsc_shape tsc_shape_t;
typedef struct {
    const tsc_shape_t* shape;
    size_t index;
} tsc_cache_entry_t;

#define TSC_POLYMORPHIC_CACHE_SIZE 4

typedef struct {
    tsc_cache_entry_t entries[TSC_POLYMORPHIC_CACHE_SIZE];
} tsc_prop_cache_t;
typedef struct tsc_promise tsc_promise_t;
typedef struct tsc_event_emitter tsc_event_emitter_t;
typedef struct tsc_event tsc_event_t;
typedef struct tsc_event_target tsc_event_target_t;
typedef struct tsc_fs_stats tsc_fs_stats_t;
typedef struct tsc_dns_lookup_result tsc_dns_lookup_result_t;
typedef struct tsc_dns_lookup_all_result tsc_dns_lookup_all_result_t;
typedef struct tsc_dns_resolve4_result tsc_dns_resolve4_result_t;
typedef struct tsc_dns_resolve6_result tsc_dns_resolve6_result_t;
typedef struct tsc_dns_resolve_ttl_result tsc_dns_resolve_ttl_result_t;
typedef struct tsc_dns_resolve_ptr_result tsc_dns_resolve_ptr_result_t;
typedef struct tsc_dns_resolve_cname_result tsc_dns_resolve_cname_result_t;
typedef struct tsc_dns_lookup_service_result tsc_dns_lookup_service_result_t;
typedef tsc_value_t (*tsc_accessor_getter_t)(void* env, tsc_value_t receiver);
typedef bool (*tsc_accessor_setter_t)(void* env, tsc_value_t receiver, tsc_value_t value);
typedef tsc_value_t (*tsc_generic_function_t)(void* env, tsc_value_t this_arg, tsc_array_t* args);
typedef struct {
    tsc_value_t value;
    void* volatile root;
    tsc_realm_t* realm;
    tsc_parse_unit_t* parse_unit;
    tsc_environment_t* lexical_environment;
    bool context_initialized;
    bool initialized;
} tsc_callable_owner_t;
void tsc_callable_owner_capture(tsc_callable_owner_t* owner);
void tsc_callable_owner_bind_name(tsc_callable_owner_t* owner, tsc_str_t* name);
/* strict is the function's own strictness (see legacy_caller_receiver). */
tsc_value_t tsc_callable_owner_get(tsc_callable_owner_t* owner, tsc_generic_function_t apply,
    void* env, double length, tsc_str_t* name, bool constructable, bool strict, tsc_str_t* source);
void tsc_callable_owner_set(tsc_callable_owner_t* owner, tsc_value_t value);
tsc_value_t tsc_value_function_with_source(tsc_value_t function, tsc_str_t* source);
typedef void (*tsc_event_listener_fn_t)(void* env, tsc_event_emitter_t* emitter, tsc_array_t* args);
typedef void (*tsc_event_target_listener_fn_t)(void* env, tsc_event_target_t* target, tsc_event_t* event);

tsc_value_t tsc_value_undefined(void);
tsc_value_t tsc_value_null(void);
tsc_value_t tsc_value_bool(bool b);
tsc_value_t tsc_value_num(double n);
tsc_value_t tsc_value_string(tsc_str_t* s);
tsc_value_t tsc_value_bigint(tsc_bigint_t* value);
tsc_value_t tsc_value_symbol(tsc_symbol_t* value);
tsc_value_t tsc_value_array(tsc_array_t* a);
tsc_value_t tsc_value_object(tsc_object_t* o);
tsc_value_t tsc_value_class(void* ptr);
tsc_value_t tsc_value_event_emitter(tsc_event_emitter_t* emitter);
tsc_value_t tsc_value_event_target(tsc_event_target_t* target);
tsc_value_t tsc_value_event(tsc_event_t* event);
tsc_event_emitter_t* tsc_value_as_event_emitter(tsc_value_t value);
tsc_event_target_t* tsc_value_as_event_target(tsc_value_t value);
tsc_event_t* tsc_value_as_event(tsc_value_t value);
tsc_value_t tsc_value_promise(tsc_promise_t* p);
tsc_value_t tsc_value_function_generic(tsc_generic_function_t fn, void* env);
tsc_value_t tsc_value_function_generic_arity(tsc_generic_function_t fn, void* env, double length);
tsc_value_t tsc_value_function_generic_named(tsc_generic_function_t fn, void* env, double length, tsc_str_t* name);
tsc_value_t tsc_value_function_class_named(tsc_generic_function_t construct, void* env, double length, tsc_str_t* name);
void tsc_value_class_add_element(tsc_value_t constructor, tsc_str_t* key, tsc_value_t initializer, bool is_static, bool is_block, bool inferred_name);
void tsc_value_class_add_private_field(tsc_value_t constructor, tsc_value_t name, tsc_value_t initializer, bool is_static, bool inferred_name);
void tsc_value_class_add_private_callable(tsc_value_t constructor, tsc_value_t name, tsc_value_t value, bool is_static, bool is_accessor, bool is_setter);
tsc_value_t tsc_value_class_add_auto_accessor(tsc_value_t constructor, tsc_value_t home, tsc_str_t* property, tsc_value_t private_name,
    tsc_str_t* name, tsc_value_t initializer, bool is_static, bool inferred_name);
typedef enum { TSC_DECORATE_METHOD, TSC_DECORATE_GETTER, TSC_DECORATE_SETTER, TSC_DECORATE_FIELD, TSC_DECORATE_ACCESSOR } tsc_decorate_kind_t;
void tsc_value_class_add_decoration(tsc_value_t constructor, tsc_decorate_kind_t kind, bool is_static, tsc_str_t* property,
    tsc_value_t private_name, tsc_value_t decorators, tsc_value_t storage);
tsc_value_t tsc_value_class_apply_decorations(tsc_value_t constructor, tsc_value_t prototype, tsc_value_t class_decorators);
void tsc_value_class_initialize_elements(tsc_value_t constructor, tsc_value_t receiver, bool is_static);
volatile tsc_value_t* tsc_value_class_name_value(tsc_value_t constructor);
void** tsc_value_class_name_root(tsc_value_t constructor);
bool* tsc_value_class_name_initialized(tsc_value_t constructor);
volatile tsc_value_t* tsc_value_class_private_name_value(tsc_value_t constructor, tsc_str_t* description);
void** tsc_value_class_private_name_root(tsc_value_t constructor, tsc_str_t* description);
typedef enum { TSC_PRIVATE_FIELD, TSC_PRIVATE_METHOD, TSC_PRIVATE_ACCESSOR } tsc_private_element_kind_t;
void tsc_value_private_add(tsc_value_t receiver, tsc_value_t name, tsc_private_element_kind_t kind,
    tsc_value_t value, tsc_value_t getter, tsc_value_t setter);
bool tsc_value_private_has(tsc_value_t receiver, tsc_value_t name);
tsc_value_t tsc_value_private_get(tsc_value_t receiver, tsc_value_t name);
tsc_value_t tsc_value_private_set(tsc_value_t receiver, tsc_value_t name, tsc_value_t value);
void tsc_value_class_set_constructor_body(tsc_value_t constructor, tsc_value_t body);
tsc_value_t tsc_value_class_construct_body(tsc_value_t constructor, tsc_value_t receiver, tsc_array_t* arguments);


tsc_value_t tsc_value_function_closure_named(tsc_generic_function_t fn, void* env, double length, tsc_str_t* name);
tsc_value_t tsc_value_function_builtin_named(tsc_generic_function_t fn, void* env, double length, tsc_str_t* name);
tsc_value_t tsc_function_constructor_value(void);
typedef enum {
    TSC_DYNAMIC_FUNCTION_ORDINARY,
    TSC_DYNAMIC_FUNCTION_GENERATOR,
    TSC_DYNAMIC_FUNCTION_ASYNC,
    TSC_DYNAMIC_FUNCTION_ASYNC_GENERATOR
} tsc_dynamic_function_kind_t;
tsc_value_t tsc_dynamic_function_prototype(tsc_dynamic_function_kind_t kind);
tsc_value_t tsc_dynamic_function_constructor_value(tsc_dynamic_function_kind_t kind);
tsc_value_t tsc_dynamic_function_value(tsc_value_t function, tsc_dynamic_function_kind_t kind);
typedef tsc_value_t (*tsc_function_source_callback_t)(tsc_dynamic_function_kind_t kind, tsc_str_t* parameters, tsc_str_t* body);
void tsc_function_set_source_callback(tsc_function_source_callback_t callback);
tsc_value_t tsc_function_create_from_source(tsc_dynamic_function_kind_t kind, tsc_value_t (*factory)(void), tsc_str_t* parameters, tsc_str_t* body);
tsc_value_t tsc_object_constructor_value(void);
tsc_value_t tsc_string_constructor_value(void);
tsc_value_t tsc_number_constructor_value(void);
tsc_value_t tsc_boolean_constructor_value(void);
tsc_value_t tsc_bigint_constructor_value(void);
tsc_value_t tsc_symbol_constructor_value(void);
tsc_value_t tsc_proxy_constructor_value(void);
/* One canonical ECMAScript Global Environment Record.  Generated Script
 * records submit one declaration collection so preflight remains atomic and
 * independent of declaration cardinality. */
typedef enum {
    TSC_GLOBAL_DECL_LEXICAL_MUTABLE,
    TSC_GLOBAL_DECL_LEXICAL_IMMUTABLE,
    TSC_GLOBAL_DECL_FUNCTION,
    TSC_GLOBAL_DECL_VAR,
    TSC_GLOBAL_DECL_EVAL_FUNCTION,
    TSC_GLOBAL_DECL_EVAL_VAR,
} tsc_global_declaration_kind_t;

typedef struct {
    tsc_str_t* name;
    tsc_global_declaration_kind_t kind;
    tsc_value_t value;
    void* value_gc_root;
} tsc_global_declaration_t;

tsc_value_t tsc_global_object(void);
void tsc_global_declaration_instantiation(tsc_global_declaration_t* declarations, size_t length);
bool tsc_global_annex_b_function_instantiation(tsc_str_t* key, bool deletable);
tsc_value_t tsc_global_lexical_initialize(tsc_str_t* key, tsc_value_t value);
void tsc_environment_declaration_instantiation(tsc_global_declaration_t* declarations, size_t length);
tsc_value_t tsc_environment_binding_initialize(tsc_str_t* key, tsc_value_t value);
/* Binding aliases retain the same scanned heap cells as closures and
 * resumable states. Source scope projection never copies language values. */
typedef struct {
    tsc_str_t* name;
    tsc_async_cell_ref_t cell;
    bool lexical;
    bool immutable;
    bool outer;
    /* A simple catch parameter: B.3.4 lets a direct eval's var share its name. */
    bool catch_parameter;
} tsc_environment_binding_ref_t;
typedef struct {
    tsc_environment_t* previous;
    tsc_environment_t* record;
} tsc_environment_scope_t;
void tsc_environment_function_enter(tsc_environment_scope_t* scope, bool arrow, bool strict);
/* Marks the current variable record's parameters as under evaluation (or done). */
void tsc_environment_parameter_phase(bool active);
void tsc_environment_object_enter(tsc_environment_scope_t* scope, tsc_value_t object);
void tsc_environment_lexical_clone(void);
tsc_environment_t* tsc_environment_module_new(void);
void tsc_environment_variable_enter(tsc_environment_scope_t* scope);
tsc_value_t tsc_environment_eval_this(void);
tsc_value_t tsc_environment_eval_home_object(void);
tsc_environment_t* tsc_environment_eval_function_record(void);
tsc_environment_t* tsc_environment_constructor_new(tsc_environment_t* parent, tsc_value_t constructor, tsc_value_t new_target, tsc_value_t receiver, bool derived);
tsc_value_t tsc_environment_get_this(tsc_environment_t* environment);
tsc_value_t tsc_environment_super_constructor(tsc_environment_t* environment);
tsc_value_t tsc_environment_super_construct(tsc_environment_t* environment, tsc_value_t superclass, tsc_value_t arguments);
tsc_value_t tsc_environment_eval_new_target(void);
void tsc_environment_require_function_context(void);
void tsc_environment_scope_leave(tsc_environment_scope_t* scope);
void tsc_environment_alias(tsc_environment_t* record, const tsc_environment_binding_ref_t* reference);
void tsc_environment_alias_variable(const tsc_environment_binding_ref_t* reference);
void tsc_environment_alias_capture(const tsc_environment_binding_ref_t* reference);
tsc_environment_t* tsc_environment_project(const tsc_environment_binding_ref_t* references, size_t length);
tsc_environment_t* tsc_environment_named_function_new(tsc_environment_t* parent, tsc_str_t* name, tsc_value_t function);
typedef struct { tsc_str_t* name; tsc_value_t identity; } tsc_environment_private_name_ref_t;
void tsc_environment_private_names_project(tsc_environment_t* record,
    const tsc_environment_private_name_ref_t* references, size_t length);
bool tsc_environment_has_private_name(tsc_str_t* name);
tsc_value_t tsc_environment_private_name(tsc_str_t* name);

typedef enum {
    TSC_REFERENCE_DECLARATIVE,
    TSC_REFERENCE_OBJECT,
    TSC_REFERENCE_GLOBAL_LEXICAL,
    TSC_REFERENCE_GLOBAL_OBJECT,
    TSC_REFERENCE_UNRESOLVABLE,
    /* A TypeScript namespace export (`N.x` in TypeScript's emit): base is
     * the address of the rooted slot holding the namespace block's object
     * (its function's parameter); Get, Set and Delete are the ordinary
     * property operations on that value, which is also the call receiver. */
    TSC_REFERENCE_PROPERTY,
} tsc_reference_kind_t;
typedef struct {
    tsc_str_t* name;
    void* volatile base;
    tsc_reference_kind_t kind;
    bool strict;
} tsc_reference_t;
tsc_reference_t tsc_environment_reference_capture(tsc_str_t* key, bool strict);
tsc_async_cell_ref_t tsc_environment_reference_cell(const tsc_reference_t* reference);
tsc_async_cell_ref_t tsc_global_reference_cell(const tsc_reference_t* reference);
tsc_reference_t* tsc_environment_annex_b_function_instantiation(tsc_str_t* key, bool deletable);
tsc_value_t tsc_environment_reference_get_captured(const tsc_reference_t* reference);
tsc_value_t tsc_environment_reference_set_captured(const tsc_reference_t* reference, tsc_value_t value);
bool tsc_environment_reference_delete_captured(const tsc_reference_t* reference);
tsc_value_t tsc_environment_reference_receiver(const tsc_reference_t* reference);
tsc_value_t tsc_environment_reference_get(tsc_str_t* key);
tsc_value_t tsc_environment_reference_read(tsc_str_t* key, bool strict);
tsc_value_t tsc_environment_reference_set(tsc_str_t* key, tsc_value_t value, bool strict);
bool tsc_environment_reference_delete(tsc_str_t* key);
tsc_str_t* tsc_environment_reference_typeof(tsc_str_t* key);
tsc_str_t* tsc_environment_reference_typeof_strict(tsc_str_t* key, bool strict);
tsc_value_t tsc_global_binding_get(tsc_str_t* key);
tsc_value_t tsc_global_binding_set(tsc_str_t* key, tsc_value_t value);
tsc_value_t tsc_global_reference_get(tsc_str_t* key);
tsc_value_t tsc_global_reference_set(tsc_str_t* key, tsc_value_t value, bool strict);
bool tsc_global_reference_delete(tsc_str_t* key);
tsc_str_t* tsc_global_reference_typeof(tsc_str_t* key);
tsc_value_t tsc_value_sloppy_this(tsc_value_t value);
tsc_value_t tsc_abort_controller_new(void);
tsc_value_t tsc_abort_controller_constructor_value(void);
tsc_value_t tsc_abort_error_value(void);
bool tsc_abort_signal_is_aborted(tsc_value_t signal);
bool tsc_abort_signal_is_native(tsc_value_t signal);
typedef void (*tsc_abort_callback_fn_t)(void* env);
void tsc_abort_signal_add_callback(tsc_value_t signal, tsc_abort_callback_fn_t fn, void* env);
void tsc_abort_signal_add_promise(tsc_value_t signal, tsc_promise_t* promise);
void tsc_abort_signal_add_timeout(tsc_value_t signal, double timeout_id);
void tsc_abort_signal_add_immediate(tsc_value_t signal, double immediate_id);

typedef enum {
    TSC_DYNAMIC_IMPORT_ATTRIBUTES_NONE = 0,
    TSC_DYNAMIC_IMPORT_ATTRIBUTES_JAVASCRIPT,
    TSC_DYNAMIC_IMPORT_ATTRIBUTES_JSON,
} tsc_dynamic_import_attribute_type_t;

/* EvaluateImportCall's runtime options/with collection and AOT host policy. */
tsc_dynamic_import_attribute_type_t tsc_dynamic_import_collect_attributes(tsc_value_t options);
void tsc_dynamic_import_validate_resource(tsc_dynamic_import_attribute_type_t attributes, bool json_resource);

bool tsc_value_is_truthy(tsc_value_t v);
bool tsc_value_is_constructable(tsc_value_t v);
bool tsc_value_instanceof(tsc_value_t object, tsc_value_t constructor);
bool tsc_value_ordinary_has_instance(tsc_value_t constructor, tsc_value_t object);
bool tsc_function_is_intrinsic_has_instance(tsc_value_t method);
bool tsc_value_number_is_integer(tsc_value_t v);
bool tsc_value_number_is_finite(tsc_value_t v);
bool tsc_value_number_is_nan(tsc_value_t v);
bool tsc_value_number_is_safe_integer(tsc_value_t v);
double tsc_value_as_num(tsc_value_t v);
double tsc_value_to_number(tsc_value_t v);
tsc_value_t tsc_value_to_bigint(tsc_value_t value);
double tsc_value_number_constructor(tsc_value_t v);
bool tsc_value_as_bool(tsc_value_t v);
tsc_str_t* tsc_value_as_string(tsc_value_t v);
tsc_bigint_t* tsc_value_as_bigint(tsc_value_t v);
tsc_symbol_t* tsc_value_as_symbol(tsc_value_t v);
tsc_array_t* tsc_value_as_array(tsc_value_t v);
void* tsc_value_as_class(tsc_value_t v);
bool tsc_value_is_promise(tsc_value_t v);
/* Return the decoded heap pointer for a NaN-boxed reference value, or NULL
 * for an immediate value.  Long-lived state that stores tsc_value_t must
 * retain this companion pointer so a conservative collector can see it. */
void* tsc_value_gc_root(tsc_value_t v);
/* Resumable regions retain completions without performing user conversions or
 * Promise resolution. Each finalization region owns its suspended completion. */
typedef enum {
    TSC_COMPLETION_NORMAL,
    TSC_COMPLETION_THROW,
    TSC_COMPLETION_RETURN
} tsc_completion_kind_t;
typedef struct {
    tsc_completion_kind_t kind;
    tsc_value_t value;
    void* value_gc_root;
    int target;
} tsc_completion_record_t;
static inline void tsc_completion_record_set(tsc_completion_record_t* record,
        tsc_completion_kind_t kind, tsc_value_t value, int target) {
    *record = (tsc_completion_record_t){ .kind = kind, .value = value,
        .value_gc_root = tsc_value_gc_root(value), .target = target };
}
static inline void tsc_completion_record_clear(tsc_completion_record_t* record) {
    tsc_completion_record_set(record, TSC_COMPLETION_NORMAL, tsc_value_undefined(), -1);
}
/* Native aggregate fields and static cells keep decoded roots in their owner.
 * Stores return the actual assigned value and release the prior referent. */
tsc_value_t tsc_value_store_rooted(tsc_value_t* slot, void* volatile* root, tsc_value_t value);
tsc_value_t tsc_value_native_field_store(tsc_value_t* slot, ptrdiff_t root_offset, tsc_value_t value);
tsc_value_t* tsc_value_native_field_slot(void* owner, size_t field_offset);
tsc_promise_t* tsc_value_as_promise(tsc_value_t v);
tsc_str_t* tsc_value_to_string(tsc_value_t v);
/* Host diagnostics inspect intrinsic storage without invoking user coercion. */
tsc_str_t* tsc_value_diagnostic_string(tsc_value_t v);
tsc_str_t* tsc_value_to_string_coercion(tsc_value_t v);
tsc_value_t tsc_value_to_property_key(tsc_value_t v);
/* Ordinary ToPropertyKey followed by the canonical String/Symbol key encoding. */
tsc_str_t* tsc_value_to_internal_property_key(tsc_value_t v);
/* SetFunctionName for a newly defined method using its evaluated key. */
tsc_value_t tsc_value_function_with_property_name(tsc_value_t function, const tsc_str_t* key, const tsc_str_t* prefix);
tsc_value_t tsc_value_prepare_property_reference(tsc_value_t base, tsc_value_t name);
tsc_str_t* tsc_value_to_explicit_string(tsc_value_t v);
tsc_str_t* tsc_value_object_to_string_tag(tsc_value_t v);
tsc_str_t* tsc_value_typeof(tsc_value_t v);
tsc_str_t* tsc_value_json_stringify(tsc_value_t v);
tsc_value_t tsc_value_json_stringify_top(tsc_value_t v);
tsc_value_t tsc_value_json_stringify_options(tsc_value_t value, tsc_value_t replacer, tsc_value_t space);
tsc_value_t tsc_structured_clone(tsc_value_t value);
tsc_value_t tsc_value_date(struct tsc_date* d);
tsc_value_t tsc_value_regexp(struct tsc_regexp* r);
double tsc_value_to_length(tsc_value_t value);
double tsc_value_to_integer_or_infinity(tsc_value_t value);
double tsc_value_to_index(tsc_value_t value);
tsc_value_t tsc_value_map(struct tsc_map* m);
tsc_value_t tsc_value_set(struct tsc_set* s);
tsc_value_t tsc_value_error(struct tsc_error* e);
/* Tests the private ErrorData witness without property access or Proxy forwarding. */
bool tsc_value_is_error(tsc_value_t value);
tsc_value_t tsc_value_buffer(struct tsc_buffer* b);
tsc_value_t tsc_value_url(struct tsc_url* url);
tsc_value_t tsc_value_url_search_params(struct tsc_url_search_params* params);
tsc_value_t tsc_value_array_buffer(struct tsc_array_buffer* buffer);
tsc_value_t tsc_data_view_constructor_value(void);
tsc_value_t tsc_data_view_prototype_value(void);
tsc_value_t tsc_value_data_view(struct tsc_data_view* view);
tsc_value_t tsc_value_text_encoder(struct tsc_text_encoder* encoder);
tsc_value_t tsc_value_text_decoder(struct tsc_text_decoder* decoder);
bool tsc_util_types_is_date(tsc_value_t v);
bool tsc_util_types_is_regexp(tsc_value_t v);
bool tsc_util_types_is_native_error(tsc_value_t v);
bool tsc_util_types_is_promise(tsc_value_t v);
bool tsc_util_types_is_map(tsc_value_t v);
bool tsc_util_types_is_set(tsc_value_t v);
bool tsc_util_types_is_typed_array(tsc_value_t v);
bool tsc_util_types_is_any_array_buffer(tsc_value_t v);
bool tsc_util_types_is_array_buffer_view(tsc_value_t v);
tsc_value_t tsc_value_apply_function(tsc_value_t fn, tsc_value_t this_arg, tsc_value_t args);
tsc_value_t tsc_value_tail_call(tsc_value_t callee, tsc_value_t receiver, tsc_value_t arguments);
tsc_value_t tsc_value_invoke(tsc_value_t receiver, const tsc_str_t* name, tsc_array_t* args);
tsc_value_t tsc_value_construct(tsc_value_t target, tsc_value_t args);
tsc_value_t tsc_value_construct_with_new_target(tsc_value_t target, tsc_value_t args, tsc_value_t new_target);
bool tsc_value_is_array(tsc_value_t v);
bool tsc_value_is_object(tsc_value_t v);
bool tsc_value_is_callable(tsc_value_t v);
bool tsc_value_is_nullish(tsc_value_t v);
bool tsc_value_is_undefined(tsc_value_t v);
tsc_value_t tsc_value_get_prop(tsc_value_t v, const tsc_str_t* key);
tsc_value_t tsc_value_get_prop_cached(tsc_value_t v, const tsc_str_t* key, tsc_prop_cache_t* cache);
tsc_value_t tsc_value_get_prop_receiver(tsc_value_t v, const tsc_str_t* key, tsc_value_t receiver);
tsc_value_t tsc_value_get_prop_receiver_cached(tsc_value_t v, const tsc_str_t* key, tsc_value_t receiver, tsc_prop_cache_t* cache);
/** Apply ECMAScript computed-key coercion once for a dynamically typed key. */
tsc_value_t tsc_value_get_computed_prop(tsc_value_t v, tsc_value_t key);
tsc_value_t tsc_value_get_computed_prop_receiver(tsc_value_t v, tsc_value_t key, tsc_value_t receiver);
tsc_value_t tsc_value_get_index(tsc_value_t v, double index);
bool tsc_value_set_index(tsc_value_t v, double index, tsc_value_t value);
bool tsc_value_set_array_own_index(tsc_value_t v, size_t idx, tsc_value_t value);
tsc_value_t tsc_value_get_symbol_prop(tsc_value_t v, tsc_symbol_t* key);
typedef struct tsc_dispose_capability tsc_dispose_capability_t;
tsc_dispose_capability_t* tsc_dispose_capability_new(void);
tsc_value_t tsc_dispose_capability_add(tsc_dispose_capability_t* capability, tsc_value_t value, bool asynchronous);
void tsc_dispose_resources_sync(tsc_dispose_capability_t* capability, tsc_completion_record_t* completion);
tsc_promise_t* tsc_dispose_resources_async_step(tsc_dispose_capability_t* capability, tsc_completion_record_t* completion);
void tsc_dispose_resources_async_resume(tsc_dispose_capability_t* capability, tsc_completion_record_t* completion, tsc_promise_t* settled);
tsc_value_t tsc_value_define_property(tsc_value_t v, tsc_str_t* key, tsc_value_t value);
bool tsc_value_define_property_desc(tsc_value_t v, tsc_str_t* key, tsc_value_t value, bool has_value, bool writable, bool has_writable, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);
bool tsc_value_define_symbol_property_desc(tsc_value_t v, tsc_symbol_t* key, tsc_value_t value, bool has_value, bool writable, bool has_writable, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);
bool tsc_value_define_property_descriptor(tsc_value_t v, tsc_str_t* key, tsc_value_t desc);
bool tsc_value_define_computed_property_descriptor(tsc_value_t v, tsc_value_t key, tsc_value_t desc);
bool tsc_value_create_data_property(tsc_value_t v, tsc_value_t key, tsc_value_t value);
bool tsc_value_define_properties_descriptor_map(tsc_value_t v, tsc_value_t descriptors);
bool tsc_value_define_accessor_desc(tsc_value_t v, tsc_str_t* key, tsc_accessor_getter_t getter, void* getter_env, bool has_getter, tsc_accessor_setter_t setter, void* setter_env, bool has_setter, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);
bool tsc_value_object_define_getter(tsc_value_t v, tsc_str_t* key, tsc_value_t getter);
bool tsc_value_object_define_setter(tsc_value_t v, tsc_str_t* key, tsc_value_t setter);
bool tsc_value_object_define_computed_getter(tsc_value_t v, tsc_value_t key, tsc_value_t getter);
bool tsc_value_object_define_computed_setter(tsc_value_t v, tsc_value_t key, tsc_value_t setter);
tsc_value_t tsc_value_object_lookup_getter(tsc_value_t v, tsc_str_t* key);
tsc_value_t tsc_value_object_lookup_setter(tsc_value_t v, tsc_str_t* key);
bool tsc_reflect_define_property_desc(tsc_value_t v, tsc_str_t* key, tsc_value_t value, bool has_value, bool writable, bool has_writable, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);
bool tsc_reflect_define_symbol_property_desc(tsc_value_t v, tsc_symbol_t* key, tsc_value_t value, bool has_value, bool writable, bool has_writable, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);
bool tsc_reflect_define_property_descriptor(tsc_value_t v, tsc_str_t* key, tsc_value_t desc);
bool tsc_reflect_define_computed_property_descriptor(tsc_value_t v, tsc_value_t key, tsc_value_t desc);
bool tsc_reflect_define_accessor_desc(tsc_value_t v, tsc_str_t* key, tsc_accessor_getter_t getter, void* getter_env, bool has_getter, tsc_accessor_setter_t setter, void* setter_env, bool has_setter, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);
tsc_value_t tsc_value_object_create(tsc_value_t prototype);
bool tsc_value_is_prototype_of(tsc_value_t prototype, tsc_value_t object);
tsc_value_t tsc_value_get_prototype_of(tsc_value_t v);
tsc_value_t tsc_value_object_prototype(void);
tsc_value_t tsc_value_number_prototype(void);
tsc_value_t tsc_value_boolean_prototype(void);
tsc_value_t tsc_value_string_prototype(void);
tsc_value_t tsc_value_bigint_prototype(void);
tsc_value_t tsc_value_symbol_prototype(void);
tsc_value_t tsc_value_object_get_prototype_of(tsc_value_t v);
bool tsc_value_set_prototype_of(tsc_value_t v, tsc_value_t prototype);
void tsc_value_object_require_valid_prototype(tsc_value_t prototype);
bool tsc_value_object_set_prototype_of(tsc_value_t v, tsc_value_t prototype);
tsc_value_t tsc_reflect_get_prototype_of(tsc_value_t v);
bool tsc_reflect_set_prototype_of(tsc_value_t v, tsc_value_t prototype);
bool tsc_value_set_prop(tsc_value_t v, tsc_str_t* key, tsc_value_t value);
bool tsc_value_set_symbol_prop(tsc_value_t v, tsc_symbol_t* key, tsc_value_t value);
bool tsc_value_set_prop_cached(tsc_value_t v, tsc_str_t* key, tsc_value_t value, tsc_prop_cache_t* cache);
bool tsc_value_set_prop_receiver(tsc_value_t v, tsc_str_t* key, tsc_value_t value, tsc_value_t receiver);
bool tsc_value_set_prop_receiver_cached(tsc_value_t v, tsc_str_t* key, tsc_value_t value, tsc_value_t receiver, tsc_prop_cache_t* cache);
bool tsc_value_set_computed_prop(tsc_value_t v, tsc_value_t key, tsc_value_t value);
bool tsc_value_set_computed_prop_receiver(tsc_value_t v, tsc_value_t key, tsc_value_t value, tsc_value_t receiver);
tsc_value_t tsc_reflect_get_prop(tsc_value_t v, const tsc_str_t* key);
tsc_value_t tsc_reflect_get_prop_cached(tsc_value_t v, const tsc_str_t* key, tsc_prop_cache_t* cache);
tsc_value_t tsc_reflect_get_prop_receiver(tsc_value_t v, const tsc_str_t* key, tsc_value_t receiver);
tsc_value_t tsc_reflect_get_computed_prop_receiver(tsc_value_t v, tsc_value_t key, tsc_value_t receiver);
tsc_value_t tsc_reflect_get_prop_receiver_cached(tsc_value_t v, const tsc_str_t* key, tsc_value_t receiver, tsc_prop_cache_t* cache);
bool tsc_reflect_set_prop(tsc_value_t v, tsc_str_t* key, tsc_value_t value);
bool tsc_reflect_set_symbol_prop(tsc_value_t v, tsc_symbol_t* key, tsc_value_t value);
bool tsc_reflect_set_computed_prop(tsc_value_t v, tsc_value_t key, tsc_value_t value);
bool tsc_reflect_set_computed_prop_receiver(tsc_value_t v, tsc_value_t key, tsc_value_t value, tsc_value_t receiver);
bool tsc_reflect_set_prop_cached(tsc_value_t v, tsc_str_t* key, tsc_value_t value, tsc_prop_cache_t* cache);
bool tsc_reflect_set_prop_receiver(tsc_value_t v, tsc_str_t* key, tsc_value_t value, tsc_value_t receiver);
bool tsc_reflect_set_prop_receiver_cached(tsc_value_t v, tsc_str_t* key, tsc_value_t value, tsc_value_t receiver, tsc_prop_cache_t* cache);
bool tsc_value_has_own_prop(tsc_value_t v, const tsc_str_t* key);
bool tsc_value_has_own_symbol_prop(tsc_value_t v, tsc_symbol_t* key);
bool tsc_value_has_own_computed_prop(tsc_value_t v, tsc_value_t key);
bool tsc_value_property_is_enumerable(tsc_value_t v, const tsc_str_t* key);
bool tsc_value_symbol_property_is_enumerable(tsc_value_t v, tsc_symbol_t* key);
bool tsc_value_computed_property_is_enumerable(tsc_value_t v, tsc_value_t key);
bool tsc_value_has_prop(tsc_value_t v, const tsc_str_t* key);
bool tsc_value_has_symbol_prop(tsc_value_t v, tsc_symbol_t* key);
bool tsc_value_has_prop_cached(tsc_value_t v, const tsc_str_t* key, tsc_prop_cache_t* cache);
bool tsc_value_has_computed_prop(tsc_value_t v, tsc_value_t key);
/* Ordered in operator: validate RHS before ordinary ToPropertyKey/HasProperty. */
bool tsc_value_in(tsc_value_t key, tsc_value_t object);
bool tsc_value_delete_prop(tsc_value_t v, tsc_str_t* key);
bool tsc_value_delete_symbol_prop(tsc_value_t v, tsc_symbol_t* key);
bool tsc_value_delete_computed_prop(tsc_value_t v, tsc_value_t key);
bool tsc_reflect_has_prop(tsc_value_t v, const tsc_str_t* key);
bool tsc_reflect_has_symbol_prop(tsc_value_t v, tsc_symbol_t* key);
bool tsc_reflect_has_computed_prop(tsc_value_t v, tsc_value_t key);
bool tsc_reflect_has_prop_cached(tsc_value_t v, const tsc_str_t* key, tsc_prop_cache_t* cache);
bool tsc_reflect_delete_prop(tsc_value_t v, tsc_str_t* key);
bool tsc_reflect_delete_symbol_prop(tsc_value_t v, tsc_symbol_t* key);
bool tsc_reflect_delete_computed_prop(tsc_value_t v, tsc_value_t key);
bool tsc_value_is_extensible(tsc_value_t v);
bool tsc_value_prevent_extensions(tsc_value_t v);
bool tsc_reflect_is_extensible(tsc_value_t v);
bool tsc_reflect_prevent_extensions(tsc_value_t v);
bool tsc_value_seal(tsc_value_t v);
bool tsc_value_freeze(tsc_value_t v);
bool tsc_value_is_sealed(tsc_value_t v);
bool tsc_value_is_frozen(tsc_value_t v);
tsc_array_t* tsc_value_own_keys(tsc_value_t v);
/* Canonical internal [[OwnPropertyKeys]] worklist. Entries are ordinary
 * strings or identity-bearing Symbol PropertyKey carriers. */
tsc_array_t* tsc_value_raw_own_keys(tsc_value_t v);
tsc_array_t* tsc_value_get_own_property_symbols(tsc_value_t v);
tsc_value_t tsc_value_get_own_property_descriptor(tsc_value_t v, tsc_str_t* key);
tsc_value_t tsc_value_get_own_property_symbol_descriptor(tsc_value_t v, tsc_symbol_t* key);
tsc_value_t tsc_value_get_own_property_computed_descriptor(tsc_value_t v, tsc_value_t key);
tsc_array_t* tsc_reflect_own_keys(tsc_value_t v);
tsc_value_t tsc_reflect_get_own_property_descriptor(tsc_value_t v, tsc_str_t* key);
tsc_value_t tsc_reflect_get_own_property_symbol_descriptor(tsc_value_t v, tsc_symbol_t* key);
tsc_value_t tsc_reflect_get_own_property_computed_descriptor(tsc_value_t v, tsc_value_t key);
tsc_value_t tsc_value_get_own_property_descriptors(tsc_value_t v);
tsc_value_t tsc_value_object_assign(tsc_value_t target, tsc_value_t source);
tsc_value_t tsc_value_copy_data_properties(tsc_value_t source, tsc_array_t* excluded_keys);
void tsc_value_copy_data_properties_into(tsc_value_t target, tsc_value_t source, tsc_array_t* excluded_keys);
double tsc_value_length(tsc_value_t v);
size_t tsc_value_length_of_array_like(tsc_value_t object);
tsc_array_t* value_array_keys(const tsc_array_t* src, bool include_length);
tsc_array_t* tsc_value_iter_values(tsc_value_t v);
typedef struct {
    tsc_value_t source;
    tsc_value_t iterator;
    tsc_value_t next_method;
    void* volatile source_gc_root;
    void* volatile iterator_gc_root;
    void* volatile next_method_gc_root;
    /* A lexical owner retains a pending returned value while user return()
     * methods run after C has left the binding/body locals. */
    void* volatile completion_gc_root;
    bool done;
} tsc_iterator_record_t;
typedef tsc_iterator_record_t tsc_sync_iterator_t;
tsc_value_t tsc_iterator_constructor_value(void);
tsc_value_t tsc_iterator_prototype_value(void);
double tsc_math_sum_precise(tsc_value_t items);
tsc_sync_iterator_t tsc_sync_iterator_open(tsc_value_t source);
tsc_sync_iterator_t tsc_for_in_iterator_open(tsc_value_t source);
tsc_sync_iterator_t tsc_sync_iterator_open_direct(tsc_value_t iterator);
tsc_sync_iterator_t tsc_sync_iterator_open_with_method(tsc_value_t source, tsc_value_t method);
bool tsc_sync_iterator_step(tsc_sync_iterator_t* iterator, tsc_value_t* value);
void tsc_sync_iterator_close(tsc_sync_iterator_t* iterator);
/* A lexical loop scope owns one iterator record. C control edges unwind these
 * guards in reverse scope order; thrown completions use close_abrupt because
 * longjmp does not execute C cleanup attributes. */
void tsc_sync_iterator_scope_cleanup(tsc_sync_iterator_t** iterator);
_Noreturn void tsc_sync_iterator_close_abrupt(tsc_sync_iterator_t* iterator, tsc_value_t error);
tsc_value_t tsc_sync_iterator_close_with_error(tsc_sync_iterator_t* iterator, tsc_value_t error);
typedef enum {
    TSC_GENERATOR_SUSPENDED_START,
    TSC_GENERATOR_EXECUTING,
    TSC_GENERATOR_SUSPENDED_YIELD,
    TSC_GENERATOR_DRAINING_QUEUE,
    TSC_GENERATOR_COMPLETED
} tsc_generator_state_t;
typedef struct tsc_generator_request {
    tsc_completion_record_t completion;
    tsc_promise_t* capability;
    struct tsc_generator_request* next;
    bool unwrapped;
} tsc_generator_request_t;
typedef struct tsc_generator {
    tsc_object_t* object;
    tsc_realm_t* realm;
    void (*resume)(void*);
    void* env;
    tsc_generator_state_t state;
    tsc_completion_record_t request;
    tsc_completion_record_t result;
    bool asynchronous;
    bool processing;
    bool awaiting_return;
    tsc_realm_t* caller_realm;
    tsc_generator_request_t *queue_head, *queue_tail;
} tsc_generator_t;
tsc_generator_t* tsc_generator_new(void (*resume)(void*), void* env, bool asynchronous);
tsc_value_t tsc_generator_value(tsc_generator_t* generator);
tsc_value_t tsc_generator_prototype_value(bool asynchronous);
bool tsc_generator_resume_enter(tsc_generator_t* generator, tsc_realm_t* caller_realm);
void tsc_generator_resume_leave(tsc_generator_t* generator, bool was_processing);
void tsc_generator_suspend(tsc_generator_t* generator, tsc_value_t value);
void tsc_generator_suspend_result(tsc_generator_t* generator, tsc_value_t result);
void tsc_generator_complete(tsc_generator_t* generator, tsc_completion_kind_t kind, tsc_value_t value);
/* One delegation invocation distinguishes method results and absent protocol
 * operations; each consumer projects its required Await/close/yield phases. */
typedef enum {
    TSC_DELEGATION_REQUEST,
    TSC_DELEGATION_RESULT,
    TSC_DELEGATION_RETURN,
    TSC_DELEGATION_CLOSE,
    TSC_DELEGATION_YIELDED
} tsc_delegation_phase_t;
tsc_delegation_phase_t tsc_generator_delegate_invoke(tsc_iterator_record_t* iterator,
    const tsc_completion_record_t* request, tsc_completion_record_t* result);
bool tsc_generator_delegate_step(tsc_sync_iterator_t* iterator,
    const tsc_completion_record_t* request, tsc_completion_record_t* result);
#if defined(__GNUC__) || defined(__clang__)
#define TSC_SYNC_ITERATOR_SCOPE(name) \
    tsc_sync_iterator_t* name __attribute__((cleanup(tsc_sync_iterator_scope_cleanup))) = NULL
#else
#error "Synchronous iterator scopes require lexical cleanup support"
#endif
tsc_value_t tsc_value_symbol_iterator(tsc_value_t v);
tsc_value_t tsc_value_symbol_iterator_method(tsc_value_t v);
tsc_value_t tsc_value_symbol_iterator_method_value(void);
tsc_value_t tsc_value_symbol_unscopables(tsc_value_t v);
tsc_array_t* tsc_value_array_from_values(tsc_value_t v);
tsc_array_t* tsc_value_collection_constructor_values(tsc_value_t v);
struct tsc_map* tsc_value_map_constructor_entries(tsc_value_t entries);
bool tsc_value_is_weak_key(tsc_value_t v);
tsc_value_t tsc_weak_map_constructor_value(void);
tsc_value_t tsc_weak_set_constructor_value(void);
tsc_value_t tsc_weak_map_prototype_value(void);
tsc_value_t tsc_weak_set_prototype_value(void);
tsc_array_t* tsc_value_object_keys(tsc_value_t v);
tsc_array_t* tsc_value_object_values(tsc_value_t v);
tsc_array_t* tsc_value_object_entries(tsc_value_t v);
tsc_value_t tsc_value_object_from_entries(tsc_value_t entries);
/* GroupBy consumes one live Iterator Record into unexposed group records.
 * Native typed Map storage is a final projection of that same collection. */
typedef struct {
    size_t key_size;
    int key_kind;
    tsc_array_box_element_fn box_key, box_group;
    tsc_array_unbox_element_fn unbox_key, unbox_group;
} tsc_group_by_map_layout_t;
tsc_value_t tsc_value_object_group_by(tsc_value_t items, tsc_value_t callback);
struct tsc_map* tsc_value_map_group_by(tsc_value_t items, tsc_value_t callback,
    const tsc_group_by_map_layout_t* layout);

typedef struct tsc_module_graph tsc_module_graph_t;
/* Generated mutable storage shares the semantic agent across dispatch
 * contexts and stays distinct for independent ECMAScript agents. */
void* tsc_agent_storage(const void* key, size_t size);
typedef struct {
    tsc_value_t (*execute)(void);
    const size_t* requests;
    size_t request_count;
    bool has_tla;
    const char* load_error;
    const char* link_error;
} tsc_module_definition_t;
tsc_module_graph_t* tsc_module_graph_new(const tsc_module_definition_t* definitions, size_t count);
tsc_value_t tsc_module_import_meta(tsc_module_graph_t* graph, size_t index);
tsc_promise_t* tsc_module_evaluate(tsc_module_graph_t* graph, size_t index);
size_t tsc_module_error_source_index(tsc_module_graph_t* graph, size_t index);
void tsc_module_require_sync(tsc_module_graph_t* graph, size_t index);

tsc_promise_t* tsc_promise_resolve(tsc_value_t value);
tsc_promise_t* tsc_promise_resolve_fs_stats(tsc_fs_stats_t* value);
tsc_promise_t* tsc_promise_resolve_buffer(tsc_buffer_t* value);
tsc_promise_t* tsc_promise_resolve_array(tsc_array_t* value);
tsc_promise_t* tsc_promise_resolve_thenable(tsc_value_t value);
/* Async completion resolves its actual result capability after finalization. */
void tsc_promise_resolve_into(tsc_promise_t* promise, tsc_value_t value);
/* Await uses PromiseResolve(%Promise%, value), including the observable
 * constructor read and intrinsic-Promise identity path. */
tsc_promise_t* tsc_promise_await(tsc_value_t value);
tsc_promise_t* tsc_promise_new_executor(tsc_array_t* arguments);
tsc_value_t tsc_promise_constructor_value(void);
tsc_value_t tsc_promise_prototype_value(void);
tsc_promise_t* tsc_promise_set_value_codec(tsc_promise_t* promise, tsc_value_t (*box)(void*));
tsc_value_t tsc_async_iterator_prototype_value(void);
tsc_iterator_record_t tsc_async_iterator_from_sync(tsc_iterator_record_t iterator);
tsc_iterator_record_t tsc_async_iterator_open(tsc_value_t value);
tsc_value_t tsc_async_iterator_next(tsc_iterator_record_t* iterator);
/* NULL means no Await is required. Incoming throws retain precedence over
 * GetMethod/Call/PromiseResolve failures and over later Await rejection. */
tsc_promise_t* tsc_async_iterator_close(tsc_iterator_record_t* iterator, bool preserve_throw);
tsc_promise_t* tsc_promise_all(tsc_value_t iterable);
tsc_promise_t* tsc_promise_reject(tsc_value_t reason);
tsc_promise_t* tsc_promise_pending(void);
tsc_promise_t* tsc_promise_settle_immediate(tsc_value_t value, bool rejected);
tsc_value_t tsc_promise_with_resolvers(void);
tsc_promise_t* tsc_promise_adopt(tsc_promise_t* promise);
void tsc_promise_fulfill_in_place(tsc_promise_t* p, tsc_value_t value);
void tsc_promise_fulfill_in_place_ptr(tsc_promise_t* p, void* ptr_result);
void tsc_promise_reject_in_place(tsc_promise_t* p, tsc_value_t reason);
void tsc_promise_adopt_into(tsc_promise_t* dest, tsc_promise_t* source);
void tsc_promise_add_callback(tsc_promise_t* p, void (*fn)(void*), void* env);
bool tsc_promise_is_fulfilled(const tsc_promise_t* p);
bool tsc_promise_is_rejected(const tsc_promise_t* p);
bool tsc_promise_is_pending(const tsc_promise_t* p);
tsc_value_t tsc_promise_value(const tsc_promise_t* p);
tsc_fs_stats_t* tsc_promise_fs_stats_value(const tsc_promise_t* p);
tsc_buffer_t* tsc_promise_buffer_value(const tsc_promise_t* p);
tsc_array_t* tsc_promise_array_value(const tsc_promise_t* p);
tsc_value_t tsc_promise_reason(const tsc_promise_t* p);

tsc_event_emitter_t* tsc_event_emitter_new(void);
void tsc_event_emitter_on(tsc_event_emitter_t* ee, tsc_str_t* event, tsc_event_listener_fn_t fn, void* env, void* identity, bool once, bool prepend);
void tsc_event_emitter_off(tsc_event_emitter_t* ee, const tsc_str_t* event, tsc_event_listener_fn_t fn, void* identity);
void tsc_event_emitter_remove_all(tsc_event_emitter_t* ee, const tsc_str_t* event);
bool tsc_event_emitter_emit(tsc_event_emitter_t* ee, const tsc_str_t* event, tsc_array_t* args);
double tsc_event_emitter_listener_count(const tsc_event_emitter_t* ee, const tsc_str_t* event);
double tsc_event_emitter_listener_count_identity(const tsc_event_emitter_t* ee, const tsc_str_t* event, void* identity);
tsc_array_t* tsc_event_emitter_listeners(const tsc_event_emitter_t* ee, const tsc_str_t* event);
tsc_array_t* tsc_event_emitter_raw_listeners(const tsc_event_emitter_t* ee, const tsc_str_t* event);
tsc_array_t* tsc_event_emitter_event_names(const tsc_event_emitter_t* ee);
void tsc_event_emitter_pause(tsc_event_emitter_t* ee);
void tsc_event_emitter_resume(tsc_event_emitter_t* ee);
bool tsc_event_emitter_is_paused(const tsc_event_emitter_t* ee);
tsc_promise_t* tsc_event_emitter_once_promise(tsc_event_emitter_t* ee, tsc_str_t* event, tsc_value_t signal);
tsc_value_t tsc_event_emitter_on_async_iterator(tsc_event_emitter_t* ee, tsc_str_t* event, tsc_value_t signal, tsc_array_t* close_events, double high_water_mark, double low_water_mark);
double tsc_event_emitter_get_default_max_listeners(void);
void tsc_event_emitter_set_default_max_listeners(double n);
void tsc_event_emitter_set_max_listeners(tsc_event_emitter_t* ee, double n);
double tsc_event_emitter_get_max_listeners(const tsc_event_emitter_t* ee);

tsc_event_t* tsc_event_new(tsc_str_t* type, bool cancelable);
tsc_str_t* tsc_event_type(const tsc_event_t* event);
tsc_event_target_t* tsc_event_target(const tsc_event_t* event);
tsc_event_target_t* tsc_event_current_target(const tsc_event_t* event);
bool tsc_event_default_prevented(const tsc_event_t* event);
bool tsc_event_cancelable(const tsc_event_t* event);
void tsc_event_prevent_default(tsc_event_t* event);
tsc_event_target_t* tsc_event_target_new(void);
void tsc_event_target_add(tsc_event_target_t* target, tsc_str_t* type, tsc_event_target_listener_fn_t fn, void* env, tsc_value_t identity, bool once, bool capture, bool passive);
void tsc_event_target_remove(tsc_event_target_t* target, const tsc_str_t* type, tsc_event_target_listener_fn_t fn, tsc_value_t identity, bool capture);
bool tsc_event_target_dispatch(tsc_event_target_t* target, tsc_event_t* event);

struct tsc_dns_lookup_result {
    tsc_str_t* error;
    tsc_str_t* address;
    double family;
};
struct tsc_dns_lookup_all_result {
    tsc_str_t* error;
    tsc_array_t* addresses;
};
struct tsc_dns_resolve4_result {
    tsc_str_t* error;
    tsc_array_t* addresses;
};
struct tsc_dns_resolve6_result {
    tsc_str_t* error;
    tsc_array_t* addresses;
};
struct tsc_dns_resolve_ttl_result {
    tsc_str_t* error;
    tsc_array_t* addresses;
};
struct tsc_dns_resolve_ptr_result {
    tsc_str_t* error;
    tsc_array_t* addresses;
};
struct tsc_dns_resolve_cname_result {
    tsc_str_t* error;
    tsc_array_t* addresses;
};
struct tsc_dns_lookup_service_result {
    tsc_str_t* error;
    tsc_str_t* hostname;
    tsc_str_t* service;
};
tsc_dns_lookup_result_t tsc_dns_lookup(tsc_str_t* hostname, double family, double hints, double order);
tsc_dns_lookup_all_result_t tsc_dns_lookup_all(tsc_str_t* hostname, double family, double hints, double order);
tsc_dns_lookup_all_result_t tsc_dns_resolve_any(tsc_str_t* hostname);
tsc_dns_resolve4_result_t tsc_dns_resolve4(tsc_str_t* hostname);
tsc_dns_resolve6_result_t tsc_dns_resolve6(tsc_str_t* hostname);
tsc_dns_resolve_ttl_result_t tsc_dns_resolve4_ttl(tsc_str_t* hostname);
tsc_dns_resolve_ttl_result_t tsc_dns_resolve6_ttl(tsc_str_t* hostname);
tsc_dns_resolve_ptr_result_t tsc_dns_resolve_ptr(tsc_str_t* address);
tsc_dns_resolve_cname_result_t tsc_dns_resolve_cname(tsc_str_t* hostname);
tsc_dns_lookup_service_result_t tsc_dns_lookup_service(tsc_str_t* address, double port);
tsc_str_t* tsc_dns_get_default_result_order(void);
void tsc_dns_set_default_result_order(tsc_str_t* order);
double tsc_net_is_ip(tsc_str_t* input);
bool tsc_net_is_ipv4(tsc_str_t* input);
bool tsc_net_is_ipv6(tsc_str_t* input);
tsc_value_t tsc_net_socket_address_new(tsc_value_t options);
tsc_value_t tsc_net_socket_address_parse(tsc_str_t* input);
tsc_value_t tsc_net_create_server(tsc_value_t connection_listener);
tsc_value_t tsc_net_create_server_tls(tsc_value_t connection_listener, void* tls_ctx);
tsc_value_t tsc_net_connect(double port, tsc_str_t* host, tsc_value_t connect_listener);
tsc_value_t tsc_net_connect_options(tsc_value_t options, tsc_value_t connect_listener);
tsc_value_t tsc_net_tls_connect(double port, tsc_str_t* host, bool reject_unauthorized, tsc_str_t* servername, tsc_value_t connect_listener);
tsc_value_t tsc_http_create_server(tsc_value_t request_listener);
tsc_value_t tsc_http_request(tsc_value_t options, tsc_value_t response_listener);
tsc_value_t tsc_http_get(tsc_value_t options, tsc_value_t response_listener);
tsc_value_t tsc_https_request(tsc_value_t options, tsc_value_t response_listener);
tsc_value_t tsc_https_get(tsc_value_t options, tsc_value_t response_listener);
tsc_value_t tsc_https_create_server(tsc_value_t options, tsc_value_t request_listener);
void tsc_http_validate_header_name(const tsc_str_t* name);
void tsc_http_validate_header_value(const tsc_str_t* name, const tsc_str_t* value);

tsc_value_t tsc_value_add(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_sub(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_mul(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_div(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_mod(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_pow(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_to_numeric(tsc_value_t v);
tsc_value_t tsc_value_inc(tsc_value_t v);
tsc_value_t tsc_value_dec(tsc_value_t v);
tsc_value_t tsc_value_neg(tsc_value_t v);
tsc_value_t tsc_value_bit_not(tsc_value_t v);
tsc_value_t tsc_value_bit_and(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_bit_or(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_bit_xor(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_shl(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_shr(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_ushr(tsc_value_t a, tsc_value_t b);
bool tsc_value_eq(tsc_value_t a, tsc_value_t b);
bool tsc_value_abstract_eq(tsc_value_t a, tsc_value_t b);
bool tsc_value_object_is(tsc_value_t a, tsc_value_t b);
int tsc_value_cmp(tsc_value_t a, tsc_value_t b);
tsc_value_t tsc_value_method_char_at(tsc_value_t recv, tsc_value_t index);
tsc_value_t tsc_value_method_char_code_at(tsc_value_t recv, tsc_value_t index);
tsc_value_t tsc_value_method_code_point_at(tsc_value_t recv, tsc_value_t index);
/* One rooted result owner serves Array species creation and indexed output. */
typedef struct {
    tsc_value_t object;
    void* volatile object_gc_root;
    size_t index;
} tsc_array_output_t;
tsc_array_output_t tsc_array_output_species(tsc_value_t original, size_t length);
void tsc_array_output_create(tsc_array_output_t* output, size_t index, tsc_value_t value);
void tsc_array_output_append(tsc_array_output_t* output, tsc_value_t value);
void tsc_array_output_set_length(tsc_array_output_t* output, size_t length);

tsc_value_t tsc_value_method_includes(tsc_value_t recv, tsc_value_t needle, tsc_value_t position);
tsc_value_t tsc_value_method_index_of(tsc_value_t recv, tsc_value_t needle, tsc_value_t position);
tsc_value_t tsc_value_method_last_index_of(tsc_value_t recv, tsc_value_t needle, tsc_value_t position);
tsc_value_t tsc_value_method_at(tsc_value_t recv, tsc_value_t index);
tsc_value_t tsc_value_method_join(tsc_value_t recv, tsc_value_t separator);
tsc_value_t tsc_value_method_pop(tsc_value_t recv);
tsc_value_t tsc_value_method_push_items(tsc_value_t recv, tsc_array_t* items);
tsc_value_t tsc_value_method_shift(tsc_value_t recv);
tsc_value_t tsc_value_method_unshift_items(tsc_value_t recv, tsc_array_t* items);
tsc_value_t tsc_value_method_concat_items(tsc_value_t recv, tsc_array_t* items);
tsc_value_t tsc_value_method_flat(tsc_value_t recv, tsc_value_t depth);
tsc_value_t tsc_value_method_fill(tsc_value_t recv, tsc_value_t value, tsc_value_t start, tsc_value_t end);
tsc_value_t tsc_value_method_copy_within(tsc_value_t recv, tsc_value_t target, tsc_value_t start, tsc_value_t end);
tsc_value_t tsc_value_method_splice(tsc_value_t recv, tsc_value_t start, tsc_value_t delete_count, size_t argc, tsc_array_t* items);
tsc_value_t tsc_value_method_sort(tsc_value_t recv, tsc_value_t compare_fn);
tsc_value_t tsc_value_method_to_sorted(tsc_value_t recv, tsc_value_t compare_fn);
tsc_value_t tsc_value_method_with(tsc_value_t recv, tsc_value_t index, tsc_value_t value);
tsc_value_t tsc_value_method_to_spliced(tsc_value_t recv, tsc_value_t start, tsc_value_t delete_count, size_t argc, tsc_array_t* items);
void tsc_value_array_flatten_value(tsc_array_output_t* out, tsc_value_t value);
tsc_value_t tsc_value_method_reverse(tsc_value_t recv);
tsc_value_t tsc_value_method_to_reversed(tsc_value_t recv);
tsc_value_t tsc_value_method_slice(tsc_value_t recv, tsc_value_t start, tsc_value_t end);
tsc_value_t tsc_value_method_keys(tsc_value_t recv);
tsc_value_t tsc_value_method_values(tsc_value_t recv);
tsc_value_t tsc_value_method_entries(tsc_value_t recv);
tsc_value_t tsc_value_method_substring(tsc_value_t recv, tsc_value_t start, tsc_value_t end);
tsc_value_t tsc_value_method_substr(tsc_value_t recv, tsc_value_t start, tsc_value_t length);
tsc_value_t tsc_value_method_replace(tsc_value_t recv, tsc_value_t search, tsc_value_t replacement);
tsc_value_t tsc_value_method_replace_all(tsc_value_t recv, tsc_value_t search, tsc_value_t replacement);
tsc_value_t tsc_value_method_split(tsc_value_t recv, tsc_value_t separator, tsc_value_t limit);
tsc_value_t tsc_value_method_match(tsc_value_t recv, tsc_value_t pattern);
tsc_value_t tsc_value_method_search(tsc_value_t recv, tsc_value_t pattern);
tsc_value_t tsc_value_method_match_all(tsc_value_t recv, tsc_value_t pattern);

tsc_object_t* tsc_object_new(void);
tsc_object_t* tsc_object_new_class(void* ptr);
/* Source-native aggregates retain their ordinary object in the same owner.
 * The prefix is shared by base and derived native layouts. */
typedef void (*tsc_native_object_initializer_t)(tsc_object_t* object);
typedef struct {
    tsc_object_t* object;
    tsc_native_object_initializer_t initialize;
} tsc_native_object_owner_t;
tsc_object_t* tsc_native_object_owner_get(tsc_native_object_owner_t* owner, void* ptr, tsc_native_object_initializer_t initialize);
void tsc_native_object_owner_attach(tsc_native_object_owner_t* owner, void* ptr, tsc_value_t receiver);
tsc_object_t* tsc_module_namespace_new(void);
bool tsc_module_namespace_define(tsc_object_t* object, tsc_str_t* key, tsc_accessor_getter_t getter);
void tsc_module_namespace_finalize(tsc_object_t* object);
tsc_value_t tsc_commonjs_default(tsc_value_t exports);
tsc_value_t tsc_commonjs_namespace(tsc_value_t exports);
tsc_value_t tsc_commonjs_ts_import_default(tsc_value_t mod);
tsc_value_t tsc_commonjs_ts_import_star(tsc_value_t mod);
bool tsc_object_set(tsc_object_t* o, tsc_str_t* key, tsc_value_t value);
bool tsc_object_set_receiver(tsc_object_t* o, tsc_str_t* key, tsc_value_t value, tsc_value_t receiver);
bool tsc_object_define(tsc_object_t* o, tsc_str_t* key, tsc_value_t value, bool writable, bool enumerable, bool configurable);
bool tsc_object_define_native_data(tsc_object_t* o, tsc_str_t* key, tsc_accessor_getter_t read, tsc_accessor_setter_t write, bool enumerable);
bool tsc_object_define_accessor(tsc_object_t* o, tsc_str_t* key, tsc_accessor_getter_t getter, void* getter_env, bool has_getter, tsc_accessor_setter_t setter, void* setter_env, bool has_setter, bool enumerable, bool has_enumerable, bool configurable, bool has_configurable);
tsc_value_t tsc_object_get_prototype_of(const tsc_object_t* o);
bool tsc_object_set_prototype_of(tsc_object_t* o, tsc_value_t prototype);
bool tsc_object_is_prototype_of(const tsc_object_t* prototype, const tsc_object_t* object);
tsc_value_t tsc_object_get(const tsc_object_t* o, const tsc_str_t* key);
tsc_value_t tsc_object_get_receiver(const tsc_object_t* o, const tsc_str_t* key, tsc_value_t receiver);
bool tsc_object_has_own(const tsc_object_t* o, const tsc_str_t* key);
bool tsc_object_property_is_enumerable(const tsc_object_t* o, const tsc_str_t* key);
bool tsc_object_has(const tsc_object_t* o, const tsc_str_t* key);
bool tsc_object_delete(tsc_object_t* o, const tsc_str_t* key);
bool tsc_object_is_extensible(const tsc_object_t* o);
bool tsc_object_prevent_extensions(tsc_object_t* o);
bool tsc_object_seal(tsc_object_t* o);
bool tsc_object_freeze(tsc_object_t* o);
bool tsc_object_is_sealed(const tsc_object_t* o);
bool tsc_object_is_frozen(const tsc_object_t* o);
tsc_array_t* tsc_object_keys_dyn(const tsc_object_t* o);
tsc_array_t* tsc_object_own_keys_dyn(const tsc_object_t* o);
tsc_array_t* tsc_object_values_dyn(const tsc_object_t* o);
tsc_array_t* tsc_object_entries_dyn(const tsc_object_t* o);

tsc_value_t tsc_json_parse(tsc_str_t* text);
tsc_value_t tsc_json_parse_options(tsc_str_t* text,tsc_value_t reviver);

typedef struct tsc_object_entry {
    /* A native entry is a view of this actual pair, including its mutations. */
    tsc_array_t* pair;
} tsc_object_entry_t;
tsc_value_t tsc_object_entry_store(tsc_object_entry_t* entry, double index, tsc_value_t value);

/* ------------- Map / Set (open-addressed hash + insertion-order array) ------------- */
typedef enum {
    TSC_KEY_NUM = 0,
    TSC_KEY_STR = 1,
    TSC_KEY_PTR = 2,
    TSC_KEY_BOOL = 3,
    TSC_KEY_VALUE = 4,
} tsc_key_kind_t;

/* Stable insertion links separate iterator position from dense native
 * storage. Deleted links carry no values; retained cursors can still reach
 * later insertions, including after clear, without a serial-number bound. */
typedef struct tsc_collection_order_node {
    struct tsc_collection_order_node* next;
    size_t index;
    bool active;
} tsc_collection_order_node_t;

typedef struct tsc_collection_order {
    tsc_collection_order_node_t* head;
    tsc_collection_order_node_t* tail;
    tsc_collection_order_node_t** entries;
} tsc_collection_order_t;

typedef struct tsc_map {
    size_t ks, vs;
    tsc_key_kind_t kk;
    size_t len, cap;          /* ordered (insertion-order) keys/values arrays */
    void* keys;
    void* values;
    void** key_roots;
    void** value_roots;
    size_t* buckets;          /* power-of-2-sized open-addressing index table */
    size_t bucket_cap;        /* always a power of 2 (or 0 before first insert) */
    tsc_collection_order_t order;
    tsc_object_t* object;
    tsc_array_box_element_fn box_key, box_value;
    tsc_array_unbox_element_fn unbox_key, unbox_value;
} tsc_map_t;

tsc_map_t* tsc_map_new(size_t ks, size_t vs, int kk, size_t initial_cap);
void tsc_map_set_raw(tsc_map_t* m, const void* k, const void* v);
void tsc_map_set_str_num(tsc_map_t* m, tsc_str_t* k, double v);
bool tsc_map_get_raw(const tsc_map_t* m, const void* k, void* out);
double tsc_map_get_str_num(const tsc_map_t* m, tsc_str_t* k, double fallback);
bool tsc_map_has_raw(const tsc_map_t* m, const void* k);
bool tsc_map_has_str(const tsc_map_t* m, tsc_str_t* k);
bool tsc_map_delete_raw(tsc_map_t* m, const void* k);
void tsc_map_clear(tsc_map_t* m);
double tsc_map_size(const tsc_map_t* m);
struct tsc_array* tsc_map_keys(const tsc_map_t* m);
struct tsc_array* tsc_map_values(const tsc_map_t* m);
tsc_value_t tsc_map_constructor_value(void);
tsc_value_t tsc_map_prototype_value(void);
tsc_value_t tsc_value_canonicalize_collection_key(tsc_value_t key);
tsc_map_t* tsc_map_set_value_codecs(tsc_map_t* map,
    tsc_array_box_element_fn box_key, tsc_array_unbox_element_fn unbox_key,
    tsc_array_box_element_fn box_value, tsc_array_unbox_element_fn unbox_value);
tsc_map_t* tsc_map_require_native_representation(tsc_map_t* map, size_t key_size, size_t value_size, int key_kind,
    tsc_array_box_element_fn box_key, tsc_array_unbox_element_fn unbox_key,
    tsc_array_box_element_fn box_value, tsc_array_unbox_element_fn unbox_value);

typedef struct tsc_set {
    size_t es;
    tsc_key_kind_t kk;
    size_t len, cap;          /* ordered (insertion-order) data array */
    void* data;
    void** value_roots;
    size_t* buckets;          /* power-of-2-sized open-addressing index table */
    size_t bucket_cap;
    tsc_collection_order_t order;
    tsc_object_t* object;
    tsc_array_box_element_fn box_value;
    tsc_array_unbox_element_fn unbox_value;
} tsc_set_t;

tsc_map_t* tsc_value_as_map(tsc_value_t v);
tsc_set_t* tsc_value_as_set(tsc_value_t v);
tsc_date_t* tsc_value_as_date(tsc_value_t v);
tsc_regexp_t* tsc_value_as_regexp(tsc_value_t v);
tsc_error_t* tsc_value_as_error(tsc_value_t v);
tsc_buffer_t* tsc_value_as_buffer(tsc_value_t v);
tsc_buffer_t* tsc_fs_data_buffer(tsc_value_t data,const tsc_str_t* encoding);
tsc_url_t* tsc_value_as_url(tsc_value_t v);
tsc_url_search_params_t* tsc_value_as_url_search_params(tsc_value_t v);
tsc_array_buffer_t* tsc_value_as_array_buffer(tsc_value_t v);
tsc_data_view_t* tsc_value_as_data_view(tsc_value_t v);
tsc_text_encoder_t* tsc_value_as_text_encoder(tsc_value_t v);
tsc_text_decoder_t* tsc_value_as_text_decoder(tsc_value_t v);

tsc_set_t* tsc_set_new(size_t es, int kk, size_t initial_cap);
void tsc_set_add_raw(tsc_set_t* s, const void* v);
void tsc_set_add_num(tsc_set_t* s, double v);
bool tsc_set_has_raw(const tsc_set_t* s, const void* v);
bool tsc_set_has_num(const tsc_set_t* s, double v);
bool tsc_set_delete_raw(tsc_set_t* s, const void* v);
void tsc_set_clear(tsc_set_t* s);
double tsc_set_size(const tsc_set_t* s);
struct tsc_array* tsc_set_values(const tsc_set_t* s);
tsc_value_t tsc_set_constructor_value(void);
tsc_value_t tsc_set_prototype_value(void);
tsc_set_t* tsc_set_set_value_codec(tsc_set_t* set,
    tsc_array_box_element_fn box_value, tsc_array_unbox_element_fn unbox_value);
tsc_set_t* tsc_set_require_native_representation(tsc_set_t* set, size_t element_size, int key_kind,
    tsc_array_box_element_fn box_value, tsc_array_unbox_element_fn unbox_value);
/* Set composition helpers — both operands must be Set<T> with matching es/kk. */

/* ------------- console ------------- */
void tsc_console_log_n(size_t n, ...);
void tsc_console_error_n(size_t n, ...);
tsc_value_t tsc_console_owner_value(void);
tsc_value_t tsc_console_module_value(bool namespace_object);
tsc_value_t tsc_console_module_export_value(tsc_str_t* name);
void tsc_console_write_values(bool error, tsc_array_t* arguments);
bool tsc_test262_capture_console(tsc_str_t* text);

/* Test262 native-host observation boundary. Linked only for conformance runs. */
void tsc_test262_begin(bool can_block);
bool tsc_atomics_can_block(void);
tsc_value_t tsc_test262_host_object(void);
typedef tsc_value_t (*tsc_test262_eval_script_callback_t)(tsc_str_t* source);
void tsc_test262_set_agent_callback(tsc_test262_eval_script_callback_t callback);
void tsc_test262_agents_finish(void);
void tsc_test262_install_current_realm_globals(void);
void tsc_test262_set_eval_script_callback(tsc_test262_eval_script_callback_t callback);
typedef tsc_value_t (*tsc_test262_direct_eval_callback_t)(tsc_str_t* source, bool strict_caller, unsigned context);
void tsc_test262_set_direct_eval_callback(tsc_test262_direct_eval_callback_t callback);
typedef tsc_value_t (*tsc_test262_indirect_eval_callback_t)(tsc_str_t* source);
void tsc_test262_set_indirect_eval_callback(tsc_test262_indirect_eval_callback_t callback);
tsc_value_t tsc_test262_direct_eval(tsc_value_t source, bool strict_caller, unsigned context);
tsc_value_t tsc_eval_indirect(tsc_array_t* args);
tsc_value_t tsc_eval_intrinsic_value(void);
tsc_value_t tsc_test262_direct_eval_call(tsc_value_t callee, tsc_value_t receiver, tsc_value_t args, bool strict_caller, unsigned context, bool tail_position);
void tsc_test262_write_normal(const char* scenario_id, bool async_test);
void tsc_test262_write_throw(const char* scenario_id, const char* origin, tsc_value_t error);
tsc_str_t* tsc_util_format_values(tsc_array_t* arguments);
bool tsc_instanceof(const char* type_chain, const char* class_name);

/* ------------- process ------------- */
typedef void (*tsc_next_tick_fn_t)(void* env);
typedef void (*tsc_microtask_fn_t)(void* env);
typedef void (*tsc_immediate_fn_t)(void* env);
typedef void (*tsc_timeout_fn_t)(void* env);
void tsc_process_exit(double code);
extern int tsc_argc;
extern char** tsc_argv;
tsc_array_t* tsc_process_argv(void);
tsc_str_t* tsc_process_argv0(void);
tsc_array_t* tsc_process_exec_argv(void);
tsc_set_t* tsc_process_allowed_node_environment_flags(void);
tsc_str_t* tsc_process_version(void);
tsc_value_t tsc_process_versions(void);
tsc_value_t tsc_process_release(void);
tsc_value_t tsc_process_features(void);
tsc_str_t* tsc_process_env_get(const tsc_str_t* name);
tsc_value_t tsc_process_env_get_value(const tsc_str_t* name);
void tsc_process_env_set(const tsc_str_t* name, const tsc_str_t* value);
bool tsc_process_env_unset(const tsc_str_t* name);
tsc_str_t* tsc_process_cwd(void);
void tsc_process_chdir(const tsc_str_t* directory);
double tsc_process_pid(void);
double tsc_process_ppid(void);
double tsc_process_getuid(void);
double tsc_process_getgid(void);
double tsc_process_geteuid(void);
double tsc_process_getegid(void);
tsc_array_t* tsc_process_getgroups(void);
double tsc_process_umask_get(void);
double tsc_process_umask_set(double mask);
double tsc_process_uptime(void);
tsc_value_t tsc_process_memory_usage(void);
double tsc_process_memory_usage_rss(void);
tsc_value_t tsc_process_cpu_usage(void);
tsc_value_t tsc_process_cpu_usage_diff(tsc_value_t previous);
tsc_value_t tsc_process_resource_usage(void);
bool tsc_process_kill(double pid, double signal);
int tsc_posix_signal_number(const tsc_str_t* signal);
tsc_array_t* tsc_process_hrtime(tsc_array_t* previous);
tsc_bigint_t* tsc_process_hrtime_bigint(void);
bool tsc_process_stdio_write(bool stderr_stream,const struct tsc_array* arguments);
bool tsc_process_stdout_write(const tsc_str_t* data);
bool tsc_process_stderr_write(const tsc_str_t* data);
bool tsc_process_stdout_write_buffer(const tsc_buffer_t* data);
bool tsc_process_stderr_write_buffer(const tsc_buffer_t* data);
void tsc_process_stdout_end(void);
void tsc_process_stderr_end(void);
bool tsc_process_stdout_writable_ended(void);
bool tsc_process_stderr_writable_ended(void);
bool tsc_process_stdio_is_tty(int fd);
double tsc_process_stdio_columns(int fd);
double tsc_process_stdio_rows(int fd);
void tsc_process_next_tick(tsc_next_tick_fn_t fn, void* env);
void tsc_process_drain_next_ticks(void);
void tsc_queue_microtask(tsc_microtask_fn_t fn, void* env);
void tsc_drain_microtasks(void);
void tsc_drain_microtasks_and_next_ticks(void);
typedef enum {
#define TSC_CALLBACK_TIMER_OPERATION(name, operation, length, action, queue, delay, actuals, module_export) TSC_CALLBACK_TIMER_##operation,
#include "tsc_callback_timers.def"
#undef TSC_CALLBACK_TIMER_OPERATION
    TSC_CALLBACK_TIMER_OPERATION_COUNT
} tsc_callback_timer_operation_t;
tsc_value_t tsc_callback_timer_value(tsc_callback_timer_operation_t operation);
tsc_value_t tsc_callback_timers_module_value(bool namespace_object);
tsc_value_t tsc_callback_timers_export_value(tsc_str_t* name);
double tsc_set_immediate(tsc_immediate_fn_t fn, void* env);
void tsc_clear_immediate(double id);
void tsc_unref_immediate(double id);
void tsc_drain_immediates(void);
double tsc_set_timeout(tsc_timeout_fn_t fn, void* env, double delay);
double tsc_set_interval(tsc_timeout_fn_t fn, void* env, double delay);
void tsc_clear_timeout(double id);
void tsc_ref_timeout(double id);
void tsc_unref_timeout(double id);
void tsc_drain_timeouts(void);
void tsc_run_event_loop(void);
typedef enum {
#define TSC_TIMERS_PROMISE_OPERATION(name, operation, delay, payload, options, queue, interval, length, scheduler) TSC_TIMERS_PROMISE_##operation,
#include "tsc_timers_promises.def"
#undef TSC_TIMERS_PROMISE_OPERATION
    TSC_TIMERS_PROMISE_OPERATION_COUNT
} tsc_timers_promise_operation_t;
tsc_value_t tsc_timers_promises_call(tsc_timers_promise_operation_t operation, tsc_array_t* arguments);
tsc_value_t tsc_timers_promises_module_value(bool namespace_object);
tsc_value_t tsc_timers_promises_export_value(tsc_str_t* name);
bool tsc_fs_libuv_pending(void);
void tsc_fs_libuv_run_once(bool block);

/* Network allowlist compiled from --allow-net (generated tsc_net_policy.c).
 * `enabled` false leaves networking unrestricted; `port` -1 means any port. */
typedef struct {
    const char* host;
    int32_t port;
} tsc_net_rule_t;
typedef struct {
    bool enabled;
    const tsc_net_rule_t* rules;
    size_t count;
} tsc_net_policy_t;
extern const tsc_net_policy_t tsc_net_policy;

/* ---------------- optional dispatch concurrency (TSC_THREADS) ----------------
 * Implemented in tsc_dispatch.c, which is compiled into the program only when
 * the emitter saw a dispatch API use. The lock/cross-post hooks below live in
 * tsc_core.c and are no-ops (or unreachable) in single-threaded builds. */
typedef struct tsc_dispatch_queue tsc_dispatch_queue_t;
typedef tsc_value_t (*tsc_dispatch_task_fn_t)(void* env);
tsc_dispatch_queue_t* tsc_dispatch_queue_serial(tsc_str_t* label);
tsc_dispatch_queue_t* tsc_dispatch_queue_concurrent(void);
tsc_value_t tsc_value_dispatch_queue(tsc_dispatch_queue_t* queue);
tsc_dispatch_queue_t* tsc_value_as_dispatch_queue(tsc_value_t value);
tsc_value_t tsc_dispatch_capture(tsc_value_t value);
tsc_promise_t* tsc_dispatch_async(tsc_dispatch_queue_t* q, tsc_dispatch_task_fn_t fn, void* env);
tsc_promise_t* tsc_dispatch_after(tsc_dispatch_queue_t* q, tsc_dispatch_task_fn_t fn, void* env, double delay_ms);
tsc_promise_t* tsc_dispatch_barrier(tsc_dispatch_queue_t* q, tsc_dispatch_task_fn_t fn, void* env);
tsc_value_t tsc_dispatch_sync(tsc_dispatch_queue_t* q, tsc_dispatch_task_fn_t fn, void* env);

/* Global recursive lock serializing rare runtime slow paths (shape
 * transitions, lazy singleton init, the Symbol registry) when TSC_THREADS. */
void tsc_runtime_lock(void);
void tsc_runtime_unlock(void);
/* True on the thread that ran tsc_bootstrap. Always true without TSC_THREADS. */
bool tsc_is_main_thread(void);
/* Post promise settlement from a worker thread to the main event loop. */
void tsc_cross_post_settle(tsc_promise_t* p, tsc_value_t value, bool is_error);
/* Bump/drop the count of dispatch tasks the event loop must wait for. */
void tsc_dispatch_task_scheduled(void);

/* ------------- fs (sync and bounded async subset) ------------- */
tsc_value_t tsc_fs_module_value(bool promises,bool namespace_import);
tsc_value_t tsc_fs_export_value(bool promises,tsc_str_t* name);
tsc_value_t tsc_fs_native_entries_value(tsc_array_t* entries,bool buffer,bool dirents);
int tsc_fs_open_flags_value(tsc_value_t value);
void tsc_fs_write_file_buffer_flags_sync(const tsc_str_t* path,const tsc_buffer_t* data,int flags,double mode,bool flush);
tsc_promise_t* tsc_fs_promises_write_file_buffer_flags_async(const tsc_str_t* path,const tsc_buffer_t* data,int flags,double mode,bool flush,tsc_value_t signal,tsc_value_t opened_options);
tsc_str_t* tsc_fs_read_file_sync(const tsc_str_t* path);
tsc_buffer_t* tsc_fs_read_file_buffer_sync(const tsc_str_t* path);
tsc_promise_t* tsc_fs_promises_read_file_async(const tsc_str_t* path, bool want_buffer, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_read_file_encoded_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_open_async(const tsc_str_t* path, const tsc_str_t* flags_str, double flags_num, bool flags_is_num, double mode);
tsc_promise_t* tsc_fs_promises_write_file_string_async(const tsc_str_t* path, const tsc_str_t* data, bool append, bool exclusive, bool update, double file_mode, bool flush, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_write_file_buffer_async(const tsc_str_t* path, const tsc_buffer_t* data, bool append, bool exclusive, bool update, double file_mode, bool flush, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_opendir_async(const tsc_str_t* path, bool recursive, const tsc_str_t* encoding, size_t buffer_size, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_readdir_async(const tsc_str_t* path, bool want_buffer, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_readdir_recursive_async(const tsc_str_t* path, bool want_buffer, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_readdir_encoded_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_readdir_recursive_encoded_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_readdir_dirents_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_readdir_recursive_dirents_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_access_async(const tsc_str_t* path, double mode, tsc_value_t signal);
void tsc_fs_write_file_sync(const tsc_str_t* path, const tsc_str_t* data);
void tsc_fs_write_file_buffer_sync(const tsc_str_t* path, const tsc_buffer_t* data);
void tsc_fs_write_file_sync_opts(const tsc_str_t* path, const tsc_str_t* data, bool append, bool exclusive);
void tsc_fs_write_file_buffer_sync_opts(const tsc_str_t* path, const tsc_buffer_t* data, bool append, bool exclusive);
void tsc_fs_write_file_sync_opts_mode(const tsc_str_t* path, const tsc_str_t* data, bool append, bool exclusive, bool update, double mode, bool flush);
void tsc_fs_write_file_buffer_sync_opts_mode(const tsc_str_t* path, const tsc_buffer_t* data, bool append, bool exclusive, bool update, double mode, bool flush);
void tsc_fs_append_file_sync(const tsc_str_t* path, const tsc_str_t* data);
void tsc_fs_append_file_buffer_sync(const tsc_str_t* path, const tsc_buffer_t* data);
bool tsc_fs_exists_sync(const tsc_str_t* path);
bool tsc_fs_exists_sync_value(tsc_value_t value);
tsc_value_t tsc_value_fs_stats(tsc_fs_stats_t* stats);
tsc_array_t* tsc_fs_readdir_sync(const tsc_str_t* path);
tsc_value_t tsc_fs_opendir_sync(const tsc_str_t* path, bool recursive, const tsc_str_t* encoding, size_t buffer_size);
tsc_array_t* tsc_fs_readdir_buffer_sync(const tsc_str_t* path);
tsc_array_t* tsc_fs_readdir_recursive_sync(const tsc_str_t* path);
tsc_array_t* tsc_fs_readdir_recursive_buffer_sync(const tsc_str_t* path);
tsc_array_t* tsc_fs_readdir_dirents_sync(const tsc_str_t* path);
tsc_array_t* tsc_fs_readdir_recursive_dirents_sync(const tsc_str_t* path);
tsc_array_t* tsc_fs_readdir_encode_names(tsc_array_t* entries, const tsc_str_t* encoding);
tsc_array_t* tsc_fs_dirents_encode_names(tsc_array_t* entries, const tsc_str_t* encoding);
tsc_fs_stats_t* tsc_fs_stat_sync(const tsc_str_t* path);
tsc_fs_stats_t* tsc_fs_stat_sync_no_throw(const tsc_str_t* path);
tsc_fs_stats_t* tsc_fs_fstat_sync(double fd);
tsc_promise_t* tsc_fs_promises_fstat_async(double fd);
tsc_promise_t* tsc_fs_promises_ftruncate_async(double fd, double length);
tsc_promise_t* tsc_fs_promises_fsync_async(double fd);
tsc_promise_t* tsc_fs_promises_fdatasync_async(double fd);
tsc_promise_t* tsc_fs_promises_fchmod_async(double fd, double mode);
tsc_promise_t* tsc_fs_promises_fchown_async(double fd, double uid, double gid);
tsc_promise_t* tsc_fs_promises_futimes_async(double fd, double atime, double mtime);
tsc_promise_t* tsc_fs_promises_stat_async(const tsc_str_t* path, bool throw_if_no_entry, tsc_value_t signal);
tsc_fs_stats_t* tsc_fs_lstat_sync(const tsc_str_t* path);
tsc_fs_stats_t* tsc_fs_lstat_sync_no_throw(const tsc_str_t* path);
tsc_promise_t* tsc_fs_promises_lstat_async(const tsc_str_t* path, bool throw_if_no_entry, tsc_value_t signal);
tsc_value_t tsc_fs_statfs_sync(const tsc_str_t* path);
tsc_promise_t* tsc_fs_promises_statfs_async(const tsc_str_t* path, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_copy_file_async(const tsc_str_t* src, const tsc_str_t* dest, double mode);
tsc_promise_t* tsc_fs_promises_cp_async(const tsc_str_t* src, const tsc_str_t* dest, bool recursive, bool force, bool error_on_exist, bool dereference, bool verbatim_symlinks, double mode, bool preserve_timestamps);
tsc_promise_t* tsc_fs_promises_rename_async(const tsc_str_t* old_path, const tsc_str_t* new_path);
tsc_promise_t* tsc_fs_promises_symlink_async(const tsc_str_t* target, const tsc_str_t* path);
tsc_promise_t* tsc_fs_promises_link_async(const tsc_str_t* existing_path, const tsc_str_t* new_path);
tsc_promise_t* tsc_fs_promises_utimes_async(const tsc_str_t* path, double atime, double mtime);
tsc_promise_t* tsc_fs_promises_lutimes_async(const tsc_str_t* path, double atime, double mtime);
tsc_promise_t* tsc_fs_promises_chmod_async(const tsc_str_t* path, double mode);
tsc_promise_t* tsc_fs_promises_chown_async(const tsc_str_t* path, double uid, double gid);
tsc_promise_t* tsc_fs_promises_lchown_async(const tsc_str_t* path, double uid, double gid);
tsc_promise_t* tsc_fs_promises_mkdir_async(const tsc_str_t* path, double mode, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_mkdir_recursive_async(const tsc_str_t* path, double mode, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_unlink_async(const tsc_str_t* path);
tsc_promise_t* tsc_fs_promises_rmdir_async(const tsc_str_t* path, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_rmdir_recursive_async(const tsc_str_t* path, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_rm_async(const tsc_str_t* path, bool force, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_rm_recursive_async(const tsc_str_t* path, bool force, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_truncate_async(const tsc_str_t* path, double len);
tsc_promise_t* tsc_fs_promises_realpath_async(const tsc_str_t* path, int encoding, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_readlink_async(const tsc_str_t* path, int encoding, tsc_value_t signal);
tsc_promise_t* tsc_fs_promises_mkdtemp_async(const tsc_str_t* prefix, int encoding, tsc_value_t signal);
tsc_str_t* tsc_fs_realpath_sync(const tsc_str_t* path);
tsc_str_t* tsc_fs_readlink_sync(const tsc_str_t* path);
void tsc_fs_symlink_sync(const tsc_str_t* target, const tsc_str_t* path);
void tsc_fs_link_sync(const tsc_str_t* existing_path, const tsc_str_t* new_path);
tsc_str_t* tsc_fs_mkdtemp_sync(const tsc_str_t* prefix);
void tsc_fs_truncate_sync(const tsc_str_t* path, double len);
void tsc_fs_utimes_sync(const tsc_str_t* path, double atime, double mtime);
void tsc_fs_lutimes_sync(const tsc_str_t* path, double atime, double mtime);
void tsc_fs_chown_sync(const tsc_str_t* path, double uid, double gid);
void tsc_fs_lchown_sync(const tsc_str_t* path, double uid, double gid);
double tsc_fs_stats_dev(const tsc_fs_stats_t* st);
double tsc_fs_stats_ino(const tsc_fs_stats_t* st);
double tsc_fs_stats_size(const tsc_fs_stats_t* st);
double tsc_fs_stats_mode(const tsc_fs_stats_t* st);
double tsc_fs_stats_nlink(const tsc_fs_stats_t* st);
double tsc_fs_stats_uid(const tsc_fs_stats_t* st);
double tsc_fs_stats_gid(const tsc_fs_stats_t* st);
double tsc_fs_stats_rdev(const tsc_fs_stats_t* st);
double tsc_fs_stats_blksize(const tsc_fs_stats_t* st);
double tsc_fs_stats_blocks(const tsc_fs_stats_t* st);
double tsc_fs_stats_atime_ms(const tsc_fs_stats_t* st);
double tsc_fs_stats_mtime_ms(const tsc_fs_stats_t* st);
double tsc_fs_stats_ctime_ms(const tsc_fs_stats_t* st);
double tsc_fs_stats_birthtime_ms(const tsc_fs_stats_t* st);
bool tsc_fs_stats_is_file(const tsc_fs_stats_t* st);
bool tsc_fs_stats_is_directory(const tsc_fs_stats_t* st);
bool tsc_fs_stats_is_symbolic_link(const tsc_fs_stats_t* st);
bool tsc_fs_stats_is_block_device(const tsc_fs_stats_t* st);
bool tsc_fs_stats_is_character_device(const tsc_fs_stats_t* st);
bool tsc_fs_stats_is_fifo(const tsc_fs_stats_t* st);
bool tsc_fs_stats_is_socket(const tsc_fs_stats_t* st);
tsc_value_t tsc_fs_dirent_constructor_value(void);
tsc_value_t tsc_fs_dirent_prototype_value(void);
tsc_value_t tsc_fs_dirent_export_owner_value(void);
tsc_value_t tsc_fs_dirent_module_value(bool namespace_import);
tsc_value_t tsc_fs_dirent_export_value(tsc_str_t* name);
tsc_value_t tsc_fs_dirent_create_value(tsc_value_t name,tsc_value_t type,tsc_value_t parent);

void tsc_fs_access_sync(const tsc_str_t* path);
void tsc_fs_access_sync_mode(const tsc_str_t* path, double mode);
void tsc_fs_chmod_sync(const tsc_str_t* path, double mode);
double tsc_fs_open_sync(const tsc_str_t* path, const tsc_str_t* flags_str, double flags_num, bool flags_is_num, double mode);
double tsc_fs_read_sync_values(tsc_array_t* arguments);
double tsc_fs_readv_sync(double fd, const tsc_array_t* buffers, double position, bool position_is_null);
double tsc_fs_write_buffer_sync(double fd, const tsc_buffer_t* buffer, double offset, double length, double position, bool position_is_null);
double tsc_fs_write_string_sync(double fd, const tsc_str_t* str, double position, bool position_is_null);
void tsc_fs_fd_sync_values(size_t operation, tsc_array_t* arguments);
void tsc_fs_fchmod_sync(double fd, double mode);
void tsc_fs_fchown_sync(double fd, double uid, double gid);
void tsc_fs_futimes_sync(double fd, double atime, double mtime);
double tsc_fs_writev_sync(double fd, const tsc_array_t* buffers, double position, bool position_is_null);
void tsc_fs_mkdir_sync(const tsc_str_t* path);
void tsc_fs_mkdir_sync_opts(const tsc_str_t* path, bool recursive, double mode);
void tsc_fs_unlink_sync(const tsc_str_t* path);
void tsc_fs_rm_sync(const tsc_str_t* path);
void tsc_fs_rm_sync_opts(const tsc_str_t* path, bool recursive, bool force);
void tsc_fs_rmdir_sync(const tsc_str_t* path);
void tsc_fs_rmdir_sync_opts(const tsc_str_t* path, bool recursive);
void tsc_fs_cp_sync_opts(const tsc_str_t* src, const tsc_str_t* dest, bool recursive, bool force, bool error_on_exist, bool dereference, bool verbatim_symlinks, double mode, bool preserve_timestamps);
void tsc_fs_copy_file_sync(const tsc_str_t* src, const tsc_str_t* dest);
void tsc_fs_copy_file_sync_mode(const tsc_str_t* src, const tsc_str_t* dest, double mode);
void tsc_fs_rename_sync(const tsc_str_t* old_path, const tsc_str_t* new_path);

/* ------------- os ------------- */
tsc_str_t* tsc_os_platform(void);
tsc_str_t* tsc_os_type(void);
tsc_str_t* tsc_os_release(void);
tsc_str_t* tsc_os_version(void);
tsc_str_t* tsc_os_endianness(void);
tsc_str_t* tsc_os_machine(void);
tsc_str_t* tsc_os_arch(void);
tsc_str_t* tsc_os_hostname(void);
tsc_str_t* tsc_os_tmpdir(void);
tsc_str_t* tsc_os_homedir(void);
double tsc_os_cpu_count(void);
double tsc_os_available_parallelism(void);
double tsc_os_totalmem(void);
double tsc_os_freemem(void);
double tsc_os_uptime(void);
tsc_array_t* tsc_os_loadavg(void);
tsc_value_t tsc_os_user_info_function(void);
tsc_value_t tsc_os_network_interfaces(void);
double tsc_os_get_priority(double pid);
void tsc_os_set_priority(double pid, double priority);
double getPriority(double pid, tsc_array_t* ignore);
void setPriority(double pid, double priority, tsc_array_t* ignore);
double tsc_date_now(void);

/* ------------- path ------------- */
/* One descriptor collection shared by native path dispatch and source emission. */
#define TSC_PATH_POSIX_OPERATIONS(X) \
    X(JOIN, join, -1) \
    X(RESOLVE, resolve, -1) \
    X(NORMALIZE, normalize, 1) \
    X(RELATIVE, relative, 2)
tsc_str_t* tsc_path_posix_values(size_t operation, tsc_array_t* arguments);
tsc_str_t* tsc_path_join(size_t n, ...);
tsc_str_t* tsc_path_resolve(size_t n, ...);
tsc_str_t* tsc_path_normalize(const tsc_str_t* p);
bool tsc_path_is_absolute(const tsc_str_t* p);
bool tsc_path_matches_glob(const tsc_str_t* path, const tsc_str_t* pattern);
tsc_str_t* tsc_path_relative(const tsc_str_t* from, const tsc_str_t* to);
tsc_str_t* tsc_path_basename(const tsc_str_t* p);
tsc_str_t* tsc_path_basename_suffix(const tsc_str_t* p, const tsc_str_t* suffix);
tsc_str_t* tsc_path_dirname(const tsc_str_t* p);
tsc_str_t* tsc_path_extname(const tsc_str_t* p);
tsc_value_t tsc_path_parse(const tsc_str_t* p);
tsc_str_t* tsc_path_format(tsc_value_t path_object);

tsc_str_t* tsc_path_win32_join(size_t n, ...);
tsc_str_t* tsc_path_win32_resolve(size_t n, ...);
tsc_str_t* tsc_path_win32_normalize(const tsc_str_t* p);
bool tsc_path_win32_is_absolute(const tsc_str_t* p);
tsc_str_t* tsc_path_win32_basename(const tsc_str_t* p);
tsc_str_t* tsc_path_win32_basename_suffix(const tsc_str_t* p, const tsc_str_t* suffix);
tsc_str_t* tsc_path_win32_dirname(const tsc_str_t* p);
tsc_str_t* tsc_path_win32_extname(const tsc_str_t* p);
tsc_value_t tsc_path_win32_parse(const tsc_str_t* p);
tsc_str_t* tsc_path_win32_format(tsc_value_t path_object);
tsc_str_t* tsc_path_win32_relative(const tsc_str_t* from, const tsc_str_t* to);
bool tsc_path_win32_matches_glob(const tsc_str_t* path, const tsc_str_t* pattern);

/* ------------- exceptions ------------- */
typedef struct tsc_throw_completion {
    tsc_value_t value;
    void* value_gc_root;
    tsc_str_t* diagnostic;
    bool initialized;
} tsc_throw_completion_t;

typedef struct tsc_try_frame {
    jmp_buf jb;
    struct tsc_try_frame* prev;
    tsc_realm_t* realm;
    tsc_parse_unit_t* parse_unit;
    tsc_environment_t* lexical_environment;
    tsc_call_activation_t* activation_top;
    void* callee_top;
    /* NaN-boxed pointer payloads and TLS slots are invisible to conservative
     * GC.  This cell is allocated before setjmp, so longjmp cannot make its
     * subsequently updated contents indeterminate with the frame's locals. */
    tsc_throw_completion_t* completion;
    bool active;
} tsc_try_frame_t;

void tsc_try_push(tsc_try_frame_t* f);
void tsc_try_pop(void);
void tsc_try_cleanup(tsc_try_frame_t* f);
#if defined(__GNUC__) || defined(__clang__)
#define TSC_TRY_FRAME(name) \
    tsc_try_frame_t name __attribute__((cleanup(tsc_try_cleanup))) = {0}
#else
#define TSC_TRY_FRAME(name) tsc_try_frame_t name = {0}
#endif
_Noreturn void tsc_throw_str(tsc_str_t* message);
_Noreturn void tsc_throw_value(tsc_value_t value);
_Noreturn void tsc_rethrow(void);
tsc_str_t* tsc_current_error(void);
tsc_value_t tsc_current_error_value(void);

tsc_value_t tsc_proxy_new(tsc_value_t target, tsc_value_t handler);
tsc_value_t tsc_proxy_revocable(tsc_value_t target, tsc_value_t handler);

static inline void tsc_array_push_value(tsc_array_t* a, tsc_value_t v) {
    void* volatile value_gc_root = tsc_value_gc_root(v);
    (void)value_gc_root;
    tsc_array_push_raw(a, &v);
}

#endif /* TSC_RUNTIME_H */

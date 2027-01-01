typedef struct tsc_fs_dirent tsc_fs_dirent_t;
#include "tsc_internal.h"
struct tsc_fs_dirent {
    tsc_object_t* object;
    tsc_str_t* name;
    tsc_str_t* parent_path;
    bool is_file;
    bool is_directory;
    bool is_symbolic_link;
    bool is_block_device;
    bool is_character_device;
    bool is_fifo;
    bool is_socket;
};
#include <arpa/nameser.h>
#include <resolv.h>
#include <sys/statvfs.h>
#include <float.h>

/* ---------------- network allowlist (--allow-net) ----------------
 * Every socket address, resolver query, and reverse lookup in the runtime goes
 * through the tsc_net_* wrappers below; the raw libc entry points are poisoned
 * after them so a new call site cannot bypass the policy. With the policy
 * enabled, a host name may be resolved only when a rule names it, and a socket
 * may connect to or bind an address only when an IP rule names it or a
 * permitted resolution produced it, with the rule's port (or any port when the
 * rule has none). Denials throw ERR_ACCESS_DENIED before the operation runs. */
typedef struct {
    uint8_t address[16]; /* IPv4 stored as an IPv4-mapped IPv6 address */
    size_t rule;
} tsc_net_resolved_t;
enum { TSC_NET_RESOLVED_MAX = 4096 };
static tsc_net_resolved_t* tsc_net_resolved;
static size_t tsc_net_resolved_len;

static bool tsc_net_address_bytes(const struct sockaddr* address, socklen_t length, uint8_t out[16], int* port) {
    if (!address) return false;
    if (address->sa_family == AF_INET && length >= (socklen_t)sizeof(struct sockaddr_in)) {
        const struct sockaddr_in* in4 = (const struct sockaddr_in*)address;
        memset(out, 0, 10);
        out[10] = 0xff;
        out[11] = 0xff;
        memcpy(out + 12, &in4->sin_addr, 4);
        if (port) *port = ntohs(in4->sin_port);
        return true;
    }
    if (address->sa_family == AF_INET6 && length >= (socklen_t)sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)address;
        memcpy(out, &in6->sin6_addr, 16);
        if (port) *port = ntohs(in6->sin6_port);
        return true;
    }
    return false;
}

static bool tsc_net_literal_bytes(const char* text, uint8_t out[16]) {
    struct in_addr in4;
    struct in6_addr in6;
    if (inet_pton(AF_INET, text, &in4) == 1) {
        memset(out, 0, 10);
        out[10] = 0xff;
        out[11] = 0xff;
        memcpy(out + 12, &in4, 4);
        return true;
    }
    if (inet_pton(AF_INET6, text, &in6) == 1) {
        memcpy(out, &in6, 16);
        return true;
    }
    return false;
}

/* Host names compare ASCII case-insensitively, ignoring one trailing dot;
 * IP literals compare by address so every spelling of one address matches. */
static bool tsc_net_rule_names(const tsc_net_rule_t* rule, const char* name) {
    uint8_t want[16], have[16];
    bool rule_literal = tsc_net_literal_bytes(rule->host, want);
    bool name_literal = tsc_net_literal_bytes(name, have);
    if (rule_literal || name_literal) return rule_literal && name_literal && memcmp(want, have, 16) == 0;
    size_t rule_len = strlen(rule->host), name_len = strlen(name);
    if (name_len > 0 && name[name_len - 1] == '.') name_len--;
    if (rule_len != name_len) return false;
    for (size_t i = 0; i < name_len; i++) {
        if (tolower((unsigned char)rule->host[i]) != tolower((unsigned char)name[i])) return false;
    }
    return true;
}

static bool tsc_net_rule_port(const tsc_net_rule_t* rule, int port, bool any_port) {
    return rule->port < 0 || (!any_port && rule->port == port);
}

__attribute__((noreturn)) static void tsc_net_deny(const char* resource) {
    tsc_error_t* error = tsc_error_new_named(tsc_str_from_lit("Error", 5),
        tsc_str_from_cstr("Access to this API has been restricted. Use --allow-net to manage permissions."));
    tsc_error_set_value_field(error, TSC_ERROR_VALUE_FIELD_code, tsc_value_string(tsc_str_from_lit("ERR_ACCESS_DENIED", 17)));
    tsc_value_set_prop(tsc_value_error(error), tsc_str_from_lit("permission", 10), tsc_value_string(tsc_str_from_lit("Net", 3)));
    tsc_value_set_prop(tsc_value_error(error), tsc_str_from_lit("resource", 8), tsc_value_string(tsc_str_from_cstr(resource)));
    tsc_throw_value(tsc_value_error(error));
}

static bool tsc_net_address_permitted(const uint8_t address[16], int port, bool any_port) {
    for (size_t i = 0; i < tsc_net_policy.count; i++) {
        const tsc_net_rule_t* rule = &tsc_net_policy.rules[i];
        uint8_t want[16];
        if (tsc_net_literal_bytes(rule->host, want) && memcmp(want, address, 16) == 0 && tsc_net_rule_port(rule, port, any_port)) return true;
    }
    bool permitted = false;
    tsc_runtime_lock();
    for (size_t i = 0; i < tsc_net_resolved_len && !permitted; i++) {
        permitted = memcmp(tsc_net_resolved[i].address, address, 16) == 0 &&
            tsc_net_rule_port(&tsc_net_policy.rules[tsc_net_resolved[i].rule], port, any_port);
    }
    tsc_runtime_unlock();
    return permitted;
}

static void tsc_net_permit_name(const char* name) {
    if (!tsc_net_policy.enabled) return;
    const char* subject = name ? name : "";
    for (size_t i = 0; i < tsc_net_policy.count; i++) {
        if (tsc_net_rule_names(&tsc_net_policy.rules[i], subject)) return;
    }
    uint8_t address[16];
    if (tsc_net_literal_bytes(subject, address) && tsc_net_address_permitted(address, 0, true)) return;
    tsc_net_deny(subject);
}

/* Remembers which rules a permitted resolution of `name` speaks for, so the
 * addresses it produced can be connected to on those rules' ports. A full
 * table records nothing more, which only ever denies. */
static void tsc_net_record(const char* name, const struct addrinfo* result) {
    if (!tsc_net_policy.enabled || !name) return;
    tsc_runtime_lock();
    for (size_t r = 0; r < tsc_net_policy.count; r++) {
        if (!tsc_net_rule_names(&tsc_net_policy.rules[r], name)) continue;
        for (const struct addrinfo* cur = result; cur; cur = cur->ai_next) {
            uint8_t address[16];
            if (!tsc_net_address_bytes(cur->ai_addr, cur->ai_addrlen, address, NULL)) continue;
            bool known = false;
            for (size_t i = 0; i < tsc_net_resolved_len && !known; i++) {
                known = tsc_net_resolved[i].rule == r && memcmp(tsc_net_resolved[i].address, address, 16) == 0;
            }
            if (known || tsc_net_resolved_len >= TSC_NET_RESOLVED_MAX) continue;
            if (!tsc_net_resolved) tsc_net_resolved = (tsc_net_resolved_t*)malloc(sizeof(tsc_net_resolved_t) * TSC_NET_RESOLVED_MAX);
            if (!tsc_net_resolved) break;
            memcpy(tsc_net_resolved[tsc_net_resolved_len].address, address, 16);
            tsc_net_resolved[tsc_net_resolved_len].rule = r;
            tsc_net_resolved_len++;
        }
    }
    tsc_runtime_unlock();
}

static void tsc_net_permit_endpoint(const struct sockaddr* address, socklen_t length, bool any_port) {
    if (!tsc_net_policy.enabled) return;
    uint8_t bytes[16];
    int port = 0;
    char text[INET6_ADDRSTRLEN + 8] = "";
    if (tsc_net_address_bytes(address, length, bytes, &port)) {
        if (tsc_net_address_permitted(bytes, port, any_port)) return;
        char host[INET6_ADDRSTRLEN] = "";
        const void* raw = address->sa_family == AF_INET
            ? (const void*)&((const struct sockaddr_in*)address)->sin_addr
            : (const void*)&((const struct sockaddr_in6*)address)->sin6_addr;
        if (inet_ntop(address->sa_family, raw, host, sizeof(host))) {
            if (any_port) snprintf(text, sizeof(text), "%s", host);
            else if (address->sa_family == AF_INET6) snprintf(text, sizeof(text), "[%s]:%d", host, port);
            else snprintf(text, sizeof(text), "%s:%d", host, port);
        }
    }
    tsc_net_deny(text);
}

static int tsc_net_guarded_getaddrinfo(const char* name, const char* service, const struct addrinfo* hints, struct addrinfo** result) {
    tsc_net_permit_name(name);
    int rc = getaddrinfo(name, service, hints, result);
    if (rc == 0 && result && *result) tsc_net_record(name, *result);
    return rc;
}

static int tsc_net_guarded_getnameinfo(const struct sockaddr* address, socklen_t length, char* host, socklen_t host_len, char* serv, socklen_t serv_len, int flags) {
    tsc_net_permit_endpoint(address, length, serv == NULL);
    return getnameinfo(address, length, host, host_len, serv, serv_len, flags);
}

static int tsc_net_guarded_res_query(const char* name, int class_, int type, unsigned char* answer, int answer_len) {
    tsc_net_permit_name(name);
    return res_query(name, class_, type, answer, answer_len);
}

/* A denied connect or bind closes `fd` before throwing so the denial does not
 * leak the descriptor the caller would otherwise close on failure. */
static int tsc_net_guarded_connect(int fd, const struct sockaddr* address, socklen_t length) {
    if (tsc_net_policy.enabled) {
        uint8_t bytes[16];
        int port = 0;
        if (!tsc_net_address_bytes(address, length, bytes, &port) || !tsc_net_address_permitted(bytes, port, false)) {
            close(fd);
            tsc_net_permit_endpoint(address, length, false);
            tsc_net_deny("");
        }
    }
    return connect(fd, address, length);
}

static int tsc_net_guarded_bind(int fd, const struct sockaddr* address, socklen_t length) {
    if (tsc_net_policy.enabled) {
        uint8_t bytes[16];
        int port = 0;
        if (!tsc_net_address_bytes(address, length, bytes, &port) || !tsc_net_address_permitted(bytes, port, false)) {
            close(fd);
            tsc_net_permit_endpoint(address, length, false);
            tsc_net_deny("");
        }
    }
    return bind(fd, address, length);
}

#pragma GCC poison getaddrinfo getnameinfo res_query res_search res_nquery res_nsearch res_send gethostbyname gethostbyname2 gethostbyaddr getaddrinfo_a connect bind sendto sendmsg

/* Async-signal-safe errno report from a forked child to its parent. A
 * failed or interrupted write must not be mistaken for a successful exec. */
/* Conversion inside a forked child: a NUL that escaped parent validation
 * terminates the child instead of unwinding into the parent's JS state. */
static char* tsc_child_cstr(const tsc_str_t* s) {
    if (!tsc_os_text_valid(s)) _exit(127);
    return cstr_dup(s);
}

static void tsc_child_report_errno(int fd, int err) {
    const char* bytes = (const char*)&err;
    size_t done = 0;
    while (done < sizeof(err)) {
        ssize_t n = write(fd, bytes + done, sizeof(err) - done);
        if (n > 0) done += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
}

static int fs_write_mode_flags(bool append,bool exclusive,bool update) {
    int flags=update?O_RDWR:O_WRONLY;
    if(!update)flags|=O_CREAT;
    if(!append&&!update)flags|=O_TRUNC;
    if(append)flags|=O_APPEND;
    if(exclusive)flags|=O_EXCL;
    return flags;
}

/* ---------------- crypto ---------------- */

static const EVP_MD* crypto_digest_lookup(const tsc_str_t* algorithm) {
    char* name=tsc_os_cstr(algorithm,"argument 'algorithm'",TSC_OS_TEXT_STRING);
    const EVP_MD* digest=EVP_get_digestbyname(name);free(name);
    if(!digest)tsc_throw_error(TSC_ERROR_ERROR,tsc_str_from_cstr("Unsupported digest algorithm"));
    return digest;
}

/* Hash and HMAC share one digest-state representation and backend lifecycle. */
typedef struct tsc_crypto_digest_state tsc_hash_t;
struct tsc_crypto_digest_state {
    bool hmac,finalized;
    const EVP_MD* md;
    EVP_MD_CTX* hash_context;
    HMAC_CTX* hmac_context;
    tsc_buffer_t* digest;
};
#ifndef TSC_NO_GC
static void crypto_digest_release(void* object,void* ignored) {
    (void)ignored;tsc_hash_t* state=object;
    if(state->hash_context)EVP_MD_CTX_free(state->hash_context);
    if(state->hmac_context)HMAC_CTX_free(state->hmac_context);
    state->hash_context=NULL;state->hmac_context=NULL;
}
#endif
static _Noreturn void crypto_digest_error(const char* message,const char* code) {
    tsc_value_t error=tsc_value_error(tsc_error_new(tsc_str_from_cstr(message)));
    void* volatile root=tsc_value_gc_root(error);
    if(code)tsc_value_set_prop(error,tsc_str_from_lit("code",4),tsc_value_string(tsc_str_from_cstr(code)));
    (void)root;tsc_throw_value(error);
}
static tsc_hash_t* crypto_digest_new(bool hmac,const tsc_str_t* algorithm,const tsc_buffer_t* key) {
    const EVP_MD* md=crypto_digest_lookup(algorithm);
    tsc_hash_t* volatile state=TSC_GC_MALLOC(sizeof(*state));memset(state,0,sizeof(*state));state->hmac=hmac;state->md=md;
    int size=EVP_MD_size(md);if(size<=0)crypto_digest_error("Unsupported digest algorithm",NULL);
    state->digest=tsc_buffer_alloc(size,0);
    if(hmac) {
        if(key&&key->len>INT_MAX)tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("HMAC key is too large"));
        state->hmac_context=HMAC_CTX_new();
        if(!state->hmac_context||HMAC_Init_ex(state->hmac_context,key&&key->len?key->data:(const void*)"",key?(int)key->len:0,md,NULL)!=1)
            crypto_digest_error("Could not initialize HMAC",NULL);
    } else {
        state->hash_context=EVP_MD_CTX_new();
        if(!state->hash_context||EVP_DigestInit_ex(state->hash_context,md,NULL)!=1)crypto_digest_error("Could not initialize hash",NULL);
    }
#ifndef TSC_NO_GC
    GC_register_finalizer_no_order(state,crypto_digest_release,NULL,NULL,NULL);
#endif
    return state;
}
static void crypto_digest_update(tsc_hash_t* state,const void* bytes,size_t length) {
    if(!state||state->finalized)crypto_digest_error("Digest already called","ERR_CRYPTO_HASH_FINALIZED");
    int ok=state->hmac?HMAC_Update(state->hmac_context,bytes,length):EVP_DigestUpdate(state->hash_context,bytes,length);
    if(ok!=1)crypto_digest_error("Could not update digest",NULL);
}
static tsc_buffer_t* crypto_digest_finish(tsc_hash_t* state) {
    if(state->finalized) {
        if(state->hmac)return tsc_buffer_alloc(0,0);
        crypto_digest_error("Digest already called","ERR_CRYPTO_HASH_FINALIZED");
    }
    unsigned int length=0;
    int ok=state->hmac?HMAC_Final(state->hmac_context,state->digest->data,&length):EVP_DigestFinal_ex(state->hash_context,state->digest->data,&length);
    if(ok!=1)crypto_digest_error("Could not finalize digest",NULL);
    if(state->hmac){HMAC_CTX_free(state->hmac_context);state->hmac_context=NULL;}
    else {EVP_MD_CTX_free(state->hash_context);state->hash_context=NULL;}
    state->finalized=true;state->digest->len=length;return state->digest;
}
typedef enum {CRYPTO_COPY,CRYPTO_TRANSFORM,CRYPTO_FLUSH_HASH,CRYPTO_UPDATE,CRYPTO_DIGEST_HASH,CRYPTO_DIGEST_HMAC,CRYPTO_FLUSH_HMAC} crypto_operation_t;
typedef struct {const char* name;crypto_operation_t operation;double length;size_t order[2];} crypto_member_t;
static const crypto_member_t crypto_members[]={
#define TSC_CRYPTO_DIGEST_METHOD(name,operation,length,hash_order,hmac_order) {#name,CRYPTO_##operation,length,{hash_order,hmac_order}},
#include "tsc_crypto_digest.def"
#undef TSC_CRYPTO_DIGEST_METHOD
};
typedef struct {const char* constructor;const char* factory;double length;} crypto_owner_descriptor_t;
static const crypto_owner_descriptor_t crypto_owners[]={
#define TSC_CRYPTO_DIGEST_OWNER(constructor,factory,length) {#constructor,#factory,length},
#include "tsc_crypto_digest.def"
#undef TSC_CRYPTO_DIGEST_OWNER
};
typedef enum {CRYPTO_EXPORT_CONSTRUCTOR,CRYPTO_EXPORT_FACTORY,CRYPTO_EXPORT_FUNCTION} crypto_export_kind_t;
typedef enum {CRYPTO_EXPORT_HASH,CRYPTO_EXPORT_HMAC,CRYPTO_EXPORT_HASHES,CRYPTO_EXPORT_RANDOM_BYTES,
    CRYPTO_EXPORT_RANDOM_FILL,CRYPTO_EXPORT_RANDOM_UUID,CRYPTO_EXPORT_TIMING_EQUAL,CRYPTO_EXPORT_PBKDF2,CRYPTO_EXPORT_SCRYPT} crypto_export_operation_t;
typedef struct {const char* key;crypto_export_kind_t kind;crypto_export_operation_t operation;const char* name;double length;bool constructible;} crypto_export_descriptor_t;
static const crypto_export_descriptor_t crypto_exports[]={
#define TSC_CRYPTO_EXPORT(key,kind,operation,name,length,constructible) {#key,CRYPTO_EXPORT_##kind,CRYPTO_EXPORT_##operation,name,length,constructible},
#include "tsc_crypto_exports.def"
#undef TSC_CRYPTO_EXPORT
};
static tsc_value_t crypto_export_apply(void*,tsc_value_t,tsc_array_t*);
typedef struct {
    tsc_value_t prototype[2],constructor[2],handle_symbol,state_symbol,finalized_symbol;
    void* prototype_root[2];void* constructor_root[2];void* symbol_root[3];
    tsc_value_t* methods;void** method_roots;
    tsc_value_t exports,factories[2],export_constructors[2];
    tsc_value_t* module_members;void** module_roots;
    void* exports_root;void* factory_roots[2];void* export_constructor_roots[2];tsc_object_t* namespace_object;
} crypto_realm_t;
static const char crypto_realm_key;
static crypto_realm_t* crypto_realm(void);
static tsc_value_t crypto_argument(tsc_array_t* args,size_t index){return args&&index<args->len?TSC_ARR(tsc_value_t,args,index):tsc_value_undefined();}
static tsc_str_t* crypto_key(const char* name){return tsc_str_from_cstr(name);}
static tsc_str_t* crypto_symbol_key(tsc_value_t symbol){return tsc_symbol_property_key(value_ptr(symbol));}
static bool crypto_is_string(tsc_value_t value){return value_is_box(value)&&value_tag(value)==TSC_VALUE_TAG_STRING;}
static tsc_str_t* crypto_encoding(tsc_value_t value){return crypto_is_string(value)?tsc_value_as_string(value):NULL;}
static bool crypto_known_encoding(const tsc_str_t* value){
    if(value&&(str_lit_eq(value,"base64url")||str_lit_eq(value,"ucs2")||str_lit_eq(value,"ucs-2")||str_lit_eq(value,"utf16le")||str_lit_eq(value,"utf-16le")))
        crypto_digest_error("Crypto digest operation cannot be represented",NULL);
    return value&&(buffer_encoding_is_utf8(value)||buffer_encoding_is_base64(value)||buffer_encoding_is_latin1(value)||buffer_encoding_is_ascii(value)||str_lit_eq(value,"hex"));
}
static void crypto_validate_options(bool hmac,tsc_value_t options){
    if(hmac||!value_is_object_value(options))return;
    static const char* keys[]={"outputLength","functionName","customization"};
    for(size_t index=0;index<sizeof(keys)/sizeof(keys[0]);++index)
        if(!tsc_value_is_undefined(tsc_value_get_prop(options,crypto_key(keys[index]))))
            crypto_digest_error("Crypto digest operation cannot be represented",NULL);
}
static tsc_buffer_t* crypto_bytes(tsc_value_t value,tsc_value_t encoding){
    if(crypto_is_string(value)) {
        tsc_str_t* volatile text=tsc_value_as_string(value);
        tsc_str_t* volatile codec=crypto_encoding(encoding);
        if(codec) {
            codec=tsc_str_to_lower(codec);
            if(!crypto_known_encoding(codec))tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Unknown digest encoding"));
            if(str_lit_eq(codec,"hex")&&(tsc_str_utf16_length(text)&1))tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Hex digest input must have an even length"));
        }
        if(!codec||buffer_encoding_is_utf8(codec))text=tsc_str_to_well_formed(text);
        return tsc_buffer_from_str(text,codec);
    }
    if(value_is_object_value(value)) {
        tsc_object_t* object=value_ptr(value);
        if(object->is_buffer)return object->class_ptr;
        if(object->is_data_view) {
            tsc_data_view_t* view=object->class_ptr;
            (void)tsc_data_view_byte_length(view);
            tsc_buffer_t* bytes=TSC_GC_MALLOC(sizeof(*bytes));memset(bytes,0,sizeof(*bytes));
            tsc_data_view_witness_t witness=tsc_data_view_witness(view);
            bytes->data=witness.data;bytes->len=witness.length;bytes->data_owner=view->buffer->data;return bytes;
        }
    }
    tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Digest data must be a string or byte view"));return NULL;
}
static tsc_hash_t* crypto_receiver_state(tsc_value_t receiver){
    tsc_value_t handle=tsc_value_get_prop(receiver,crypto_symbol_key(crypto_realm()->handle_symbol));
    if(!value_is_object_value(handle)||!((tsc_object_t*)value_ptr(handle))->is_crypto_digest)
        tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Digest method requires a crypto handle"));
    return ((tsc_object_t*)value_ptr(handle))->class_ptr;
}
static void crypto_define(tsc_value_t object,tsc_str_t* name,tsc_value_t value,bool enumerable){
    (void)tsc_value_define_property_desc(object,name,value,true,true,true,enumerable,true,true,true);
}
static tsc_value_t crypto_owner(tsc_hash_t* state,tsc_value_t options,tsc_value_t prototype){
    tsc_hash_t* volatile state_root=state;void* volatile roots[]={tsc_value_gc_root(options),tsc_value_gc_root(prototype)};
    crypto_realm_t* realm=crypto_realm();
    tsc_value_t owner=tsc_value_object(tsc_object_new());void* volatile owner_root=tsc_value_gc_root(owner);
    (void)tsc_value_object_set_prototype_of(owner,prototype);
    tsc_object_t* volatile handle=tsc_object_new();handle->is_crypto_digest=true;handle->class_ptr=state;
    crypto_define(owner,crypto_symbol_key(realm->handle_symbol),tsc_value_object(handle),true);
    tsc_value_t public_state=tsc_value_object(tsc_object_new());void* volatile public_root=tsc_value_gc_root(public_state);
    crypto_define(public_state,crypto_symbol_key(realm->finalized_symbol),tsc_value_bool(false),true);
    crypto_define(owner,crypto_symbol_key(realm->state_symbol),public_state,true);
    crypto_define(owner,crypto_key("_options"),options,true);
    (void)state_root;(void)roots;(void)owner_root;(void)public_root;return owner;
}
static tsc_value_t crypto_digest_method(void* env,tsc_value_t receiver,tsc_array_t* args){
    const crypto_member_t* member=env;crypto_realm_t* realm=crypto_realm();tsc_value_t public_state=tsc_value_undefined();
    void* volatile receiver_root=tsc_value_gc_root(receiver);void* volatile public_root=NULL;
    bool finalized=false;
    if(member->operation==CRYPTO_UPDATE||member->operation==CRYPTO_COPY||member->operation==CRYPTO_DIGEST_HASH||member->operation==CRYPTO_DIGEST_HMAC){
        public_state=tsc_value_get_prop(receiver,crypto_symbol_key(realm->state_symbol));public_root=tsc_value_gc_root(public_state);
        finalized=tsc_value_is_truthy(tsc_value_get_prop(public_state,crypto_symbol_key(realm->finalized_symbol)));
        if(finalized&&member->operation!=CRYPTO_DIGEST_HMAC)crypto_digest_error("Digest already called","ERR_CRYPTO_HASH_FINALIZED");
    }
    tsc_hash_t* volatile state=finalized?NULL:crypto_receiver_state(receiver);
    if(member->operation==CRYPTO_UPDATE||member->operation==CRYPTO_COPY) {
        if(finalized)crypto_digest_error("Digest already called","ERR_CRYPTO_HASH_FINALIZED");
        if(member->operation==CRYPTO_COPY) {
            crypto_validate_options(false,crypto_argument(args,0));
            tsc_hash_t* volatile copy=TSC_GC_MALLOC(sizeof(*copy));memset(copy,0,sizeof(*copy));copy->md=state->md;
            copy->hash_context=EVP_MD_CTX_new();
            if(!copy->hash_context||!state->hash_context||EVP_MD_CTX_copy_ex(copy->hash_context,state->hash_context)!=1)crypto_digest_error("Could not copy digest",NULL);
            copy->digest=tsc_buffer_alloc(EVP_MD_size(copy->md),0);
#ifndef TSC_NO_GC
            GC_register_finalizer_no_order(copy,crypto_digest_release,NULL,NULL,NULL);
#endif
            return crypto_owner(copy,crypto_argument(args,0),realm->prototype[0]);
        }
        tsc_buffer_t* volatile bytes=crypto_bytes(crypto_argument(args,0),crypto_argument(args,1));
        crypto_digest_update(state,bytes->data,bytes->len);return receiver;
    }
    if(member->operation==CRYPTO_TRANSFORM) {
        tsc_buffer_t* volatile bytes=crypto_bytes(crypto_argument(args,0),crypto_argument(args,1));crypto_digest_update(state,bytes->data,bytes->len);
        return tsc_value_apply_function(crypto_argument(args,2),tsc_value_undefined(),tsc_value_array(tsc_array_new(sizeof(tsc_value_t),1)));
    }
    if(member->operation==CRYPTO_FLUSH_HASH||member->operation==CRYPTO_FLUSH_HMAC) {
        tsc_value_t push=tsc_value_get_prop(receiver,crypto_key("push"));void* volatile push_root=tsc_value_gc_root(push);
        tsc_array_t* volatile actuals=tsc_array_new(sizeof(tsc_value_t),1);tsc_array_push_value(actuals,tsc_value_buffer(crypto_digest_finish(state)));
        (void)tsc_value_apply_function(push,receiver,tsc_value_array(actuals));
        if(member->operation==CRYPTO_FLUSH_HMAC){
            public_state=tsc_value_get_prop(receiver,crypto_symbol_key(realm->state_symbol));public_root=tsc_value_gc_root(public_state);
            tsc_value_set_prop(public_state,crypto_symbol_key(realm->finalized_symbol),tsc_value_bool(true));
        }
        (void)push_root;return tsc_value_apply_function(crypto_argument(args,0),tsc_value_undefined(),tsc_value_array(tsc_array_new(sizeof(tsc_value_t),1)));
    }
    if(finalized&&member->operation==CRYPTO_DIGEST_HASH)crypto_digest_error("Digest already called","ERR_CRYPTO_HASH_FINALIZED");
    tsc_value_t encoding_value=crypto_argument(args,0);
    tsc_str_t* volatile encoding=tsc_value_is_truthy(encoding_value)?tsc_str_to_lower(tsc_value_to_string(encoding_value)):NULL;
    bool known_encoding=crypto_known_encoding(encoding);
    if(finalized&&encoding&&!str_lit_eq(encoding,"buffer")&&!known_encoding)tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Unknown digest encoding"));
    tsc_buffer_t* volatile bytes=finalized?tsc_buffer_alloc(0,0):crypto_digest_finish(state);
    tsc_value_t result=known_encoding?tsc_value_string(tsc_buffer_to_string(bytes,encoding)):tsc_value_buffer(bytes);
    void* volatile result_root=tsc_value_gc_root(result);
    tsc_value_set_prop(public_state,crypto_symbol_key(realm->finalized_symbol),tsc_value_bool(true));
    (void)receiver_root;(void)public_root;(void)result_root;return result;
}
static tsc_value_t crypto_construct(void* env,tsc_value_t receiver,tsc_array_t* args){
    (void)receiver;bool hmac=(uintptr_t)env!=0;
    tsc_value_t prototype=tsc_value_get_prototype_from_constructor(tsc_value_current_new_target(),hmac?TSC_INTRINSIC_DEFAULT_CRYPTO_HMAC_PROTOTYPE:TSC_INTRINSIC_DEFAULT_CRYPTO_HASH_PROTOTYPE);
    void* volatile prototype_root=tsc_value_gc_root(prototype);
    tsc_value_t algorithm=crypto_argument(args,0),options=crypto_argument(args,hmac?2:1);
    if(!crypto_is_string(algorithm))tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Digest algorithm must be a string"));
    crypto_validate_options(hmac,options);
    tsc_hash_t* volatile state;
    if(hmac){tsc_value_t encoding=tsc_value_is_undefined(options)||value_is_null_value(options)?tsc_value_undefined():tsc_value_get_prop(options,crypto_key("encoding"));
        tsc_buffer_t* volatile key=crypto_bytes(crypto_argument(args,1),encoding);state=crypto_digest_new(true,tsc_value_as_string(algorithm),key);
    }else state=crypto_digest_new(false,tsc_value_as_string(algorithm),NULL);
    (void)prototype_root;return crypto_owner(state,options,prototype);
}
static tsc_value_t crypto_apply(void* env,tsc_value_t receiver,tsc_array_t* args){
    (void)receiver;bool hmac=(uintptr_t)env!=0;
    crypto_realm_t* realm=crypto_realm();
    tsc_value_t result=tsc_value_construct(realm->constructor[hmac],tsc_value_array(args));
    void* volatile root=tsc_value_gc_root(result);
    if(hmac&&tsc_value_instanceof(receiver,realm->constructor[1])){
        tsc_str_t* keys[]={crypto_symbol_key(realm->handle_symbol),crypto_symbol_key(realm->state_symbol),crypto_key("_options")};
        for(size_t index=0;index<sizeof(keys)/sizeof(keys[0]);++index)tsc_value_set_prop(receiver,keys[index],tsc_value_get_prop(result,keys[index]));
        (void)root;return tsc_value_undefined();
    }
    (void)root;return result;
}
static tsc_value_t crypto_export_constructor_apply(void* env,tsc_value_t receiver,tsc_array_t* args){
    return tsc_value_apply_function(crypto_realm()->constructor[(uintptr_t)env],receiver,tsc_value_array(args));
}
static tsc_value_t crypto_export_constructor_construct(void* env,tsc_value_t receiver,tsc_array_t* args){
    (void)receiver;return tsc_value_construct_with_new_target(crypto_realm()->constructor[(uintptr_t)env],tsc_value_array(args),tsc_value_current_new_target());
}
static tsc_value_t crypto_factory(void* env,tsc_value_t receiver,tsc_array_t* args){
    (void)receiver;return tsc_crypto_digest_create_value((uintptr_t)env!=0,args);
}
static tsc_value_t crypto_export_get(void* env,tsc_value_t receiver){(void)receiver;return *(tsc_value_t*)env;}
static tsc_value_t crypto_default_get(void* env,tsc_value_t receiver){(void)receiver;return ((crypto_realm_t*)env)->exports;}
static crypto_realm_t* crypto_realm(void){
    crypto_realm_t* realm=tsc_realm_state_get(&crypto_realm_key);if(realm)return realm;
    realm=TSC_GC_MALLOC(sizeof(*realm));memset(realm,0,sizeof(*realm));tsc_realm_state_set(&crypto_realm_key,realm);
    realm->handle_symbol=tsc_value_symbol(tsc_symbol_new(crypto_key("kHandle")));realm->symbol_root[0]=tsc_value_gc_root(realm->handle_symbol);
    realm->state_symbol=tsc_value_symbol(tsc_symbol_new(crypto_key("kState")));realm->symbol_root[1]=tsc_value_gc_root(realm->state_symbol);
    realm->finalized_symbol=tsc_value_symbol(tsc_symbol_new(crypto_key("kFinalized")));realm->symbol_root[2]=tsc_value_gc_root(realm->finalized_symbol);
    for(size_t index=0;index<2;++index){
        realm->prototype[index]=tsc_value_object(tsc_object_new());realm->prototype_root[index]=tsc_value_gc_root(realm->prototype[index]);
        realm->constructor[index]=tsc_value_function_named_kind(crypto_apply,crypto_construct,(void*)(uintptr_t)index,crypto_owners[index].length,crypto_key(crypto_owners[index].constructor),TSC_FUNCTION_IDENTITY_BUILTIN);
        tsc_function_identity_t* identity=tsc_value_gc_root(realm->constructor[index]);realm->constructor_root[index]=identity;identity->construct_allocates_receiver=false;
        identity->construct_default_prototype=index?TSC_INTRINSIC_DEFAULT_CRYPTO_HMAC_PROTOTYPE:TSC_INTRINSIC_DEFAULT_CRYPTO_HASH_PROTOTYPE;
        tsc_function_identity_set_own_prototype(identity,realm->prototype[index]);identity->func_prototype_writable=true;
        crypto_define(realm->prototype[index],crypto_key("constructor"),realm->constructor[index],false);
    }
    size_t count=sizeof(crypto_members)/sizeof(crypto_members[0]);
    realm->methods=TSC_GC_MALLOC(tsc_alloc_size((size_t)(count), sizeof(*realm->methods)));realm->method_roots=TSC_GC_MALLOC(tsc_alloc_size((size_t)(count), sizeof(*realm->method_roots)));
    for(size_t index=0;index<count;++index){
        const crypto_member_t* member=&crypto_members[index];
        realm->methods[index]=tsc_value_function_named_kind(crypto_digest_method,crypto_digest_method,(void*)member,member->length,crypto_key(member->name),TSC_FUNCTION_IDENTITY_GENERIC);
        realm->method_roots[index]=tsc_value_gc_root(realm->methods[index]);
    }
    for(size_t kind=0;kind<2;++kind)for(size_t order=1;order<=count;++order)for(size_t index=0;index<count;++index)
        if(crypto_members[index].order[kind]==order)crypto_define(realm->prototype[kind],crypto_key(crypto_members[index].name),realm->methods[index],true);
    realm->exports=tsc_value_object(tsc_object_new());realm->exports_root=tsc_value_gc_root(realm->exports);
    realm->namespace_object=tsc_module_namespace_new();
    for(size_t index=0;index<sizeof(crypto_owners)/sizeof(crypto_owners[0]);++index){
        const crypto_owner_descriptor_t* owner=&crypto_owners[index];
        realm->factories[index]=tsc_value_function_named_kind(crypto_factory,crypto_factory,(void*)(uintptr_t)index,owner->length,crypto_key(owner->factory),TSC_FUNCTION_IDENTITY_GENERIC);
        realm->factory_roots[index]=tsc_value_gc_root(realm->factories[index]);
        realm->export_constructors[index]=tsc_value_function_named_kind(crypto_export_constructor_apply,crypto_export_constructor_construct,(void*)(uintptr_t)index,owner->length,crypto_key("deprecated"),TSC_FUNCTION_IDENTITY_GENERIC);
        tsc_function_identity_t* exported=tsc_value_gc_root(realm->export_constructors[index]);realm->export_constructor_roots[index]=exported;
        exported->construct_allocates_receiver=false;exported->construct_default_prototype=index?TSC_INTRINSIC_DEFAULT_CRYPTO_HMAC_PROTOTYPE:TSC_INTRINSIC_DEFAULT_CRYPTO_HASH_PROTOTYPE;
        tsc_function_identity_set_own_prototype(exported,realm->prototype[index]);exported->func_prototype_writable=true;
        (void)tsc_value_object_set_prototype_of(realm->export_constructors[index],realm->constructor[index]);
    }
    size_t export_count=sizeof(crypto_exports)/sizeof(*crypto_exports);
    realm->module_members=TSC_GC_MALLOC(tsc_alloc_size((size_t)(export_count), sizeof(*realm->module_members)));
    realm->module_roots=TSC_GC_MALLOC(tsc_alloc_size((size_t)(export_count), sizeof(*realm->module_roots)));
    memset(realm->module_roots,0,export_count*sizeof(*realm->module_roots));
    for(size_t index=0;index<export_count;++index){
        const crypto_export_descriptor_t* entry=&crypto_exports[index];
        if(entry->kind==CRYPTO_EXPORT_CONSTRUCTOR)realm->module_members[index]=realm->export_constructors[entry->operation==CRYPTO_EXPORT_HMAC];
        else if(entry->kind==CRYPTO_EXPORT_FACTORY)realm->module_members[index]=realm->factories[entry->operation==CRYPTO_EXPORT_HMAC];
        else realm->module_members[index]=tsc_value_function_named_kind(crypto_export_apply,NULL,(void*)entry,entry->length,crypto_key(entry->name),
            entry->constructible?TSC_FUNCTION_IDENTITY_GENERIC:TSC_FUNCTION_IDENTITY_BUILTIN);
        realm->module_roots[index]=tsc_value_gc_root(realm->module_members[index]);
        crypto_define(realm->exports,crypto_key(entry->key),realm->module_members[index],true);
        (void)tsc_object_define_accessor(realm->namespace_object,crypto_key(entry->key),crypto_export_get,&realm->module_members[index],true,NULL,NULL,false,true,true,false,true);
    }
    (void)tsc_object_define_accessor(realm->namespace_object,crypto_key("default"),crypto_default_get,realm,true,NULL,NULL,false,true,true,false,true);
    tsc_module_namespace_finalize(realm->namespace_object);
    return realm;
}
static double crypto_export_number(tsc_value_t value){
    if(value_is_box(value))tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Crypto numeric argument must be a number"));
    return value_as_num(value);
}
tsc_value_t tsc_crypto_digest_prototype_value(bool hmac){return crypto_realm()->prototype[hmac];}
tsc_value_t tsc_crypto_digest_create_value(bool hmac,tsc_array_t* args){return tsc_value_construct(crypto_realm()->constructor[hmac],tsc_value_array(args));}

/* Node ERR_OUT_OF_RANGE validation for crypto sizes and counts that reach
 * OpenSSL's int parameters; out-of-range doubles are rejected before any
 * (int) conversion, which would otherwise be undefined behavior. */
static _Noreturn void crypto_range_error(const char* name,const char* requirement,double value) {
    tsc_str_t* received=tsc_str_from_num(value);
    if(isfinite(value)&&value==floor(value)&&fabs(value)>4294967296.0) {
        /* Node addNumericalSeparator groups large integers by thousands. */
        size_t start=received->len&&received->data[0]=='-'?1:0,i=received->len;
        tsc_str_t* tail=tsc_str_from_lit("",0);
        for(;i>=start+4;i-=3)tail=tsc_str_concat_n(3,tsc_str_from_lit("_",1),tsc_str_from_lit(received->data+i-3,3),tail);
        received=tsc_str_concat(tsc_str_from_lit(received->data,i),tail);
    }
    tsc_str_t* message=tsc_str_concat_n(5,tsc_str_from_lit("The value of \"",14),tsc_str_from_cstr(name),
        tsc_str_from_lit("\" is out of range. It must be ",30),tsc_str_from_cstr(requirement),
        tsc_str_concat(tsc_str_from_lit(". Received ",11),received));
    tsc_error_t* error=tsc_error_new_named(tsc_str_from_lit("RangeError",10),message);
    tsc_error_set_value_field(error,TSC_ERROR_VALUE_FIELD_code,tsc_value_string(tsc_str_from_lit("ERR_OUT_OF_RANGE",16)));
    tsc_throw_value(tsc_value_error(error));
}
static void crypto_int32(double value,const char* name,double minimum,const char* requirement) {
    if(!isfinite(value)||value!=floor(value))crypto_range_error(name,"an integer",value);
    if(value<minimum||value>2147483647.0)crypto_range_error(name,requirement,value);
}
/* RAND_bytes takes an int count; fill arbitrarily large regions in chunks so
 * no byte is left unrandomized behind a truncated length. */
static void crypto_random_fill(uint8_t* data,size_t length,const char* failure) {
    while(length) {
        int chunk=length>(size_t)INT_MAX?INT_MAX:(int)length;
        if(RAND_bytes(data,chunk)!=1)crypto_digest_error(failure,NULL);
        data+=chunk;length-=(size_t)chunk;
    }
}

tsc_buffer_t* tsc_crypto_random_bytes(double size) {
    if (!(size >= 0 && size <= 2147483647.0)) crypto_range_error("size", ">= 0 && <= 2147483647", size);
    tsc_buffer_t* out = tsc_buffer_alloc(size, 0);
    crypto_random_fill(out->data, out->len, "crypto.randomBytes entropy generation failed");
    return out;
}

tsc_str_t* tsc_crypto_random_uuid(void) {
    tsc_buffer_t* bytes = tsc_crypto_random_bytes(16.0);
    bytes->data[6] = (uint8_t)((bytes->data[6] & 0x0fu) | 0x40u);
    bytes->data[8] = (uint8_t)((bytes->data[8] & 0x3fu) | 0x80u);
    static const char hex[] = "0123456789abcdef";
    tsc_str_t* out = str_alloc(36);
    char* p = (char*)out->data;
    size_t pos = 0;
    for (size_t i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) p[pos++] = '-';
        p[pos++] = hex[bytes->data[i] >> 4];
        p[pos++] = hex[bytes->data[i] & 0x0f];
    }
    return out;
}

tsc_buffer_t* tsc_crypto_random_fill_sync(tsc_buffer_t* buffer, double offset, double size, bool offset_is_null, bool size_is_null) {
    if (!buffer) {
        tsc_throw_str(tsc_str_from_cstr("crypto.randomFillSync: buffer is null"));
        return NULL;
    }
    size_t off = 0;
    if (!offset_is_null) {
        if (isnan(offset) || isinf(offset) || offset < 0) {
            tsc_throw_str(tsc_str_from_cstr("crypto.randomFillSync: offset must be a non-negative finite number"));
            return NULL;
        }
        off = (size_t)offset;
        if (off > buffer->len) {
            tsc_throw_str(tsc_str_from_cstr("crypto.randomFillSync: offset is out of bounds"));
            return NULL;
        }
    }
    size_t len = buffer->len - off;
    if (!size_is_null) {
        if (isnan(size) || isinf(size) || size < 0) {
            tsc_throw_str(tsc_str_from_cstr("crypto.randomFillSync: size must be a non-negative finite number"));
            return NULL;
        }
        len = (size_t)size;
        if (off + len > buffer->len) {
            tsc_throw_str(tsc_str_from_cstr("crypto.randomFillSync: offset + size is out of bounds"));
            return NULL;
        }
    }
    if (len == 0) {
        return buffer;
    }
    uint8_t* ptr = buffer->data + off;
    crypto_random_fill(ptr, len, "crypto.randomFillSync entropy generation failed");
    return buffer;
}


bool tsc_crypto_timing_safe_equal(const tsc_buffer_t* a, const tsc_buffer_t* b) {
    if (!a || !b || a->len != b->len) {
        tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("crypto.timingSafeEqual: inputs must have the same byte length"));
    }
    return a->len == 0 || CRYPTO_memcmp(a->data, b->data, a->len) == 0;
}

static tsc_buffer_t* crypto_pbkdf2_bytes(const void* password_data, size_t password_len, const void* salt_data, size_t salt_len, double iterations, double keylen, const tsc_str_t* digest) {
    crypto_int32(iterations, "iterations", 1, ">= 1 && <= 2147483647");
    crypto_int32(keylen, "keylen", 0, ">= 0 && <= 2147483647");
    if (password_len > (size_t)INT_MAX || salt_len > (size_t)INT_MAX)
        tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("crypto.pbkdf2Sync: password and salt must be at most 2147483647 bytes"));

    const EVP_MD* md = crypto_digest_lookup(digest);

    /* Node derives through OpenSSL's KDF API, which rejects empty output
     * (Node 26's message; Bun returns an empty Buffer instead). */
    if (keylen == 0) tsc_throw_error(TSC_ERROR_ERROR, tsc_str_from_cstr("PBKDF2 derivation failed"));
    tsc_buffer_t* out = tsc_buffer_alloc(keylen, 0.0);

    int res = PKCS5_PBKDF2_HMAC(
        (const char*)password_data, (int)password_len,
        (const unsigned char*)salt_data, (int)salt_len,
        (int)iterations, md, (int)out->len, out->data
    );

    if (res != 1) {
        tsc_throw_error(TSC_ERROR_ERROR,tsc_str_from_cstr("crypto.pbkdf2Sync: PKCS5_PBKDF2_HMAC failed"));
    }

    return out;
}

static tsc_buffer_t* crypto_scrypt_bytes(const void* password_data, size_t password_len, const void* salt_data, size_t salt_len, double keylen, double N, double r, double p, double maxmem) {
    if (isnan(keylen) || isinf(keylen) || keylen < 0) {
        tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("crypto.scryptSync: keylen must be a non-negative finite number"));
    }
    if (isnan(N) || isinf(N) || N <= 1 || ((uint64_t)N & ((uint64_t)N - 1)) != 0) {
        tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("crypto.scryptSync: N must be a power of two greater than 1"));
    }
    if (isnan(r) || isinf(r) || r <= 0) {
        tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("crypto.scryptSync: r must be a positive finite number"));
    }
    if (isnan(p) || isinf(p) || p <= 0) {
        tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("crypto.scryptSync: p must be a positive finite number"));
    }
    if (isnan(maxmem) || isinf(maxmem) || maxmem <= 0) {
        tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("crypto.scryptSync: maxmem must be a positive finite number"));
    }

    tsc_buffer_t* out = tsc_buffer_alloc(keylen, 0.0);
    if (out->len == 0) {
        return out;
    }

    int res = EVP_PBE_scrypt(
        (const char*)password_data, password_len,
        (const unsigned char*)salt_data, salt_len,
        (uint64_t)N, (uint64_t)r, (uint64_t)p, (uint64_t)maxmem,
        out->data, (size_t)out->len
    );

    if (res != 1) {
        tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("crypto.scryptSync: EVP_PBE_scrypt failed"));
    }

    return out;
}

static void crypto_digest_name(const OBJ_NAME* entry,void* env) {
    const EVP_MD* digest=EVP_get_digestbyname(entry->name);
    if(!digest||EVP_MD_size(digest)<=0)return;
    EVP_MD_CTX* context=EVP_MD_CTX_new();
    bool available=context&&EVP_DigestInit_ex(context,digest,NULL)==1;
    EVP_MD_CTX_free(context);if(!available)return;
    tsc_str_t* name=tsc_str_from_cstr(entry->name);
    tsc_array_push_raw(env,&name);
}
tsc_array_t* tsc_crypto_get_hashes(void) {
    tsc_array_t* volatile names=tsc_array_new(sizeof(tsc_str_t*),16);
    OPENSSL_init_crypto(OPENSSL_INIT_ADD_ALL_DIGESTS,NULL);
    OBJ_NAME_do_all_sorted(OBJ_NAME_TYPE_MD_METH,crypto_digest_name,names);
    return names;
}



tsc_buffer_t* tsc_child_process_exec_sync(const tsc_str_t* command, const tsc_str_t* cwd, const tsc_str_t* input, const tsc_array_t* env, const tsc_str_t* shell, double uid, double gid, double max_buffer, double timeout_ms, int timeout_signal) {
    if (!command) tsc_throw_str(tsc_str_from_cstr("child_process.execSync command required"));
    tsc_array_t* args = tsc_array_new(sizeof(tsc_str_t*), 2);
    tsc_str_t* flag = tsc_str_from_lit("-c", 2);
    tsc_str_t* cmd = (tsc_str_t*)command;
    tsc_array_push_raw(args, &flag);
    tsc_array_push_raw(args, &cmd);
    return tsc_child_process_exec_file_sync(shell ? shell : tsc_str_from_lit("/bin/sh", 7), args, cwd, input, env, NULL, NULL, uid, gid, max_buffer, timeout_ms, timeout_signal);
}

tsc_array_t* child_shell_args(const tsc_str_t* command, const tsc_array_t* args);
void child_capture_append(uint8_t** data, size_t* len, size_t* cap, const uint8_t* chunk, size_t n);
void child_capture_append_limited(uint8_t** data, size_t* len, size_t* cap, const uint8_t* chunk, size_t n, size_t max_len, bool* exceeded);

double child_now_millis(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

void child_apply_env(const tsc_array_t* env) {
    if (!env) return;
    for (size_t i = 0; i < env->len; i++) {
        tsc_str_t* pair = TSC_ARR(tsc_str_t*, env, i);
        if (!pair) continue;
        char* raw = tsc_child_cstr(pair);
        (void)putenv(raw);
    }
}

bool child_has_id_option(double value) {
    return !isnan(value) && !isinf(value) && value >= 0.0;
}

int child_apply_ids(double uid, double gid) {
    if (child_has_id_option(gid) && setgid((gid_t)gid) != 0) return errno;
    if (child_has_id_option(uid) && setuid((uid_t)uid) != 0) return errno;
    return 0;
}

size_t child_max_buffer_limit(double max_buffer) {
    if (isnan(max_buffer) || isinf(max_buffer) || max_buffer < 0.0) return SIZE_MAX;
    if (max_buffer >= (double)SIZE_MAX) return SIZE_MAX;
    return (size_t)floor(max_buffer);
}

tsc_buffer_t* tsc_child_process_exec_file_sync(const tsc_str_t* file, const tsc_array_t* args, const tsc_str_t* cwd, const tsc_str_t* input, const tsc_array_t* env, const tsc_str_t* shell, const tsc_str_t* argv0, double uid, double gid, double max_buffer, double timeout_ms, int timeout_signal) {
    if (!file) tsc_throw_str(tsc_str_from_cstr("child_process.execFileSync file required"));
    const tsc_str_t* actual_file = file;
    const tsc_array_t* actual_args = args;
    if (shell) {
        actual_file = shell;
        actual_args = child_shell_args(file, args);
    }
    int out_pipe[2];
    int err_pipe[2];
    int exec_err_pipe[2];
    int in_pipe[2] = { -1, -1 };
    if (pipe(out_pipe) != 0) tsc_panic("child_process.execFileSync pipe failed");
    if (pipe(err_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        tsc_panic("child_process.execFileSync stderr pipe failed");
    }
    if (pipe(exec_err_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        tsc_panic("child_process.execFileSync exec-error pipe failed");
    }
    int exec_err_flags = fcntl(exec_err_pipe[1], F_GETFD);
    if (exec_err_flags >= 0) (void)fcntl(exec_err_pipe[1], F_SETFD, exec_err_flags | FD_CLOEXEC);
    if (input && pipe(in_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        close(exec_err_pipe[0]);
        close(exec_err_pipe[1]);
        tsc_panic("child_process.execFileSync stdin pipe failed");
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        close(exec_err_pipe[0]);
        close(exec_err_pipe[1]);
        if (input) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        tsc_panic("child_process.execFileSync fork failed");
    }
    if (pid == 0) {
        close(out_pipe[0]);
        close(err_pipe[0]);
        close(exec_err_pipe[0]);
        if (input) close(in_pipe[1]);
        if (dup2(out_pipe[1], STDOUT_FILENO) < 0) {
            int err = errno;
            tsc_child_report_errno(exec_err_pipe[1], err);
            _exit(127);
        }
        if (dup2(err_pipe[1], STDERR_FILENO) < 0) {
            int err = errno;
            tsc_child_report_errno(exec_err_pipe[1], err);
            _exit(127);
        }
        if (input && dup2(in_pipe[0], STDIN_FILENO) < 0) {
            int err = errno;
            tsc_child_report_errno(exec_err_pipe[1], err);
            _exit(127);
        }
        close(out_pipe[1]);
        close(err_pipe[1]);
        if (input) close(in_pipe[0]);
        if (cwd) {
            char* cwd_cstr = tsc_child_cstr(cwd);
            if (chdir(cwd_cstr) != 0) {
                int err = errno;
                tsc_child_report_errno(exec_err_pipe[1], err);
                _exit(127);
            }
            free(cwd_cstr);
        }
        child_apply_env(env);
        int id_err = child_apply_ids(uid, gid);
        if (id_err != 0) {
            tsc_child_report_errno(exec_err_pipe[1], id_err);
            _exit(127);
        }

        size_t argc = 1 + (actual_args ? actual_args->len : 0);
        char** argv = (char**)calloc(argc + 1, sizeof(char*));
        if (!argv) {
            int err = errno ? errno : ENOMEM;
            tsc_child_report_errno(exec_err_pipe[1], err);
            _exit(127);
        }
        argv[0] = tsc_child_cstr(argv0 ? argv0 : actual_file);
        for (size_t i = 1; i < argc; i++) {
            tsc_str_t* arg = TSC_ARR(tsc_str_t*, actual_args, i - 1);
            argv[i] = tsc_child_cstr(arg ? arg : tsc_str_from_lit("", 0));
        }
        argv[argc] = NULL;
        char* exec_file = tsc_child_cstr(actual_file);
        execvp(exec_file, argv);
        int err = errno;
        tsc_child_report_errno(exec_err_pipe[1], err);
        _exit(127);
    }

    close(out_pipe[1]);
    close(err_pipe[1]);
    close(exec_err_pipe[1]);
    if (input) {
        close(in_pipe[0]);
        size_t written = 0;
        while (written < input->len) {
            ssize_t n = write(in_pipe[1], input->data + written, input->len - written);
            if (n > 0) {
                written += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(in_pipe[1]);
    }

    size_t len = 0;
    size_t cap = 256;
    size_t stderr_len = 0;
    size_t stderr_cap = 256;
    uint8_t* data = (uint8_t*)malloc(cap);
    uint8_t* stderr_data = (uint8_t*)malloc(stderr_cap);
    if (!data || !stderr_data) tsc_panic("child_process.execFileSync out of memory");

    struct pollfd fds[2];
    fds[0].fd = out_pipe[0];
    fds[0].events = POLLIN;
    fds[1].fd = err_pipe[0];
    fds[1].events = POLLIN;
    int open_fds = 2;
    bool timed_out = false;
    bool max_buffer_exceeded = false;
    bool killed_for_max_buffer = false;
    size_t max_buffer_len = child_max_buffer_limit(max_buffer);
    int kill_signal = timeout_signal > 0 ? timeout_signal : SIGTERM;
    double deadline = (!isnan(timeout_ms) && !isinf(timeout_ms) && timeout_ms >= 0.0)
        ? child_now_millis() + timeout_ms
        : -1.0;
    while (open_fds > 0) {
        int poll_timeout = -1;
        if (!timed_out && deadline >= 0.0) {
            double remaining = deadline - child_now_millis();
            if (remaining <= 0.0) {
                (void)kill(pid, kill_signal);
                timed_out = true;
            } else if (remaining > (double)INT_MAX) {
                poll_timeout = INT_MAX;
            } else {
                poll_timeout = (int)ceil(remaining);
                if (poll_timeout < 1) poll_timeout = 1;
            }
        }
        int rc = poll(fds, 2, poll_timeout);
        if (rc < 0) {
            if (errno == EINTR) continue;
            free(data);
            free(stderr_data);
            tsc_panic("child_process.execFileSync poll failed");
        }
        if (rc == 0 && !timed_out && deadline >= 0.0) {
            (void)kill(pid, kill_signal);
            timed_out = true;
            continue;
        }
        for (int i = 0; i < 2; i++) {
            if (fds[i].fd < 0) continue;
            if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
            uint8_t chunk[256];
            ssize_t n = read(fds[i].fd, chunk, sizeof(chunk));
            if (n > 0) {
                if (i == 0) {
                    child_capture_append_limited(&data, &len, &cap, chunk, (size_t)n, max_buffer_len, &max_buffer_exceeded);
                } else {
                    child_capture_append_limited(&stderr_data, &stderr_len, &stderr_cap, chunk, (size_t)n, max_buffer_len, &max_buffer_exceeded);
                }
                if (max_buffer_exceeded && !killed_for_max_buffer && !timed_out) {
                    (void)kill(pid, SIGTERM);
                    killed_for_max_buffer = true;
                }
            } else if (n == 0) {
                close(fds[i].fd);
                fds[i].fd = -1;
                open_fds--;
            } else if (errno != EINTR) {
                free(data);
                free(stderr_data);
                tsc_panic("child_process.execFileSync failed while reading output");
            }
        }
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            free(data);
            free(stderr_data);
            close(exec_err_pipe[0]);
            tsc_panic("child_process.execFileSync wait failed");
        }
    }
    int exec_error = 0;
    for (;;) {
        ssize_t n = read(exec_err_pipe[0], &exec_error, sizeof(exec_error));
        if (n >= 0 || errno != EINTR) break;
    }
    close(exec_err_pipe[0]);
    if (timed_out) {
        free(data);
        free(stderr_data);
        tsc_throw_str(tsc_str_from_cstr("child_process.execFileSync command timed out"));
    }
    if (max_buffer_exceeded) {
        free(data);
        free(stderr_data);
        tsc_throw_str(tsc_str_from_cstr("child_process.execFileSync maxBuffer exceeded"));
    }
    if (exec_error) {
        free(data);
        free(stderr_data);
        tsc_throw_str(tsc_str_concat_n(2,
            tsc_str_from_lit("child_process.execFileSync failed: ", 35),
            child_errno_name(exec_error)));
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(data);
        free(stderr_data);
        tsc_throw_str(tsc_str_from_cstr("child_process.execFileSync command failed"));
    }

    tsc_buffer_t* out = tsc_buffer_alloc((double)len, 0);
    if (len > 0) memcpy(out->data, data, len);
    free(data);
    free(stderr_data);
    return out;
}

void child_capture_append(uint8_t** data, size_t* len, size_t* cap, const uint8_t* chunk, size_t n) {
    if (*len + n > *cap) {
        while (*len + n > *cap) *cap *= 2;
        *data = (uint8_t*)realloc(*data, *cap);
        if (!*data) tsc_panic("child_process.spawnSync out of memory");
    }
    memcpy(*data + *len, chunk, n);
    *len += n;
}

void child_capture_append_limited(uint8_t** data, size_t* len, size_t* cap, const uint8_t* chunk, size_t n, size_t max_len, bool* exceeded) {
    size_t remaining = *len < max_len ? max_len - *len : 0;
    size_t take = n < remaining ? n : remaining;
    if (take > 0) child_capture_append(data, len, cap, chunk, take);
    if (take < n) *exceeded = true;
}

tsc_str_t* child_capture_string(const uint8_t* data, size_t len) {
    tsc_str_t* out = str_alloc(len);
    if (len > 0) memcpy((char*)out->data, data, len);
    return out;
}

tsc_value_t child_capture_value(const uint8_t* data, size_t len, bool return_utf8) {
    if (return_utf8) return tsc_value_string(child_capture_string(data, len));
    tsc_buffer_t* out = tsc_buffer_alloc((double)len, 0);
    if (len > 0) memcpy(out->data, data, len);
    return tsc_value_buffer(out);
}

tsc_str_t* child_signal_name(int sig) {
    switch (sig) {
#ifdef SIGHUP
        case SIGHUP: return tsc_str_from_lit("SIGHUP", 6);
#endif
#ifdef SIGINT
        case SIGINT: return tsc_str_from_lit("SIGINT", 6);
#endif
#ifdef SIGQUIT
        case SIGQUIT: return tsc_str_from_lit("SIGQUIT", 7);
#endif
#ifdef SIGILL
        case SIGILL: return tsc_str_from_lit("SIGILL", 6);
#endif
#ifdef SIGTRAP
        case SIGTRAP: return tsc_str_from_lit("SIGTRAP", 7);
#endif
#ifdef SIGABRT
        case SIGABRT: return tsc_str_from_lit("SIGABRT", 7);
#endif
#ifdef SIGBUS
        case SIGBUS: return tsc_str_from_lit("SIGBUS", 6);
#endif
#ifdef SIGFPE
        case SIGFPE: return tsc_str_from_lit("SIGFPE", 6);
#endif
#ifdef SIGKILL
        case SIGKILL: return tsc_str_from_lit("SIGKILL", 7);
#endif
#ifdef SIGUSR1
        case SIGUSR1: return tsc_str_from_lit("SIGUSR1", 7);
#endif
#ifdef SIGSEGV
        case SIGSEGV: return tsc_str_from_lit("SIGSEGV", 7);
#endif
#ifdef SIGUSR2
        case SIGUSR2: return tsc_str_from_lit("SIGUSR2", 7);
#endif
#ifdef SIGPIPE
        case SIGPIPE: return tsc_str_from_lit("SIGPIPE", 7);
#endif
#ifdef SIGALRM
        case SIGALRM: return tsc_str_from_lit("SIGALRM", 7);
#endif
#ifdef SIGTERM
        case SIGTERM: return tsc_str_from_lit("SIGTERM", 7);
#endif
        default: return tsc_str_from_lit("SIGUNKNOWN", 10);
    }
}

tsc_str_t* child_errno_name(int err) {
    switch (err) {
#ifdef EACCES
        case EACCES: return tsc_str_from_lit("EACCES", 6);
#endif
#ifdef ELOOP
        case ELOOP: return tsc_str_from_lit("ELOOP", 5);
#endif
#ifdef ENAMETOOLONG
        case ENAMETOOLONG: return tsc_str_from_lit("ENAMETOOLONG", 12);
#endif
#ifdef ENOENT
        case ENOENT: return tsc_str_from_lit("ENOENT", 6);
#endif
#ifdef ENOEXEC
        case ENOEXEC: return tsc_str_from_lit("ENOEXEC", 7);
#endif
#ifdef ENOMEM
        case ENOMEM: return tsc_str_from_lit("ENOMEM", 6);
#endif
#ifdef ENOTDIR
        case ENOTDIR: return tsc_str_from_lit("ENOTDIR", 7);
#endif
        default: return tsc_str_from_lit("EUNKNOWN", 8);
    }
}

tsc_str_t* child_shell_quote_arg(const tsc_str_t* arg) {
    if (!arg) return tsc_str_from_lit("''", 2);
    size_t extra = 2;
    for (size_t i = 0; i < arg->len; i++) {
        extra += arg->data[i] == '\'' ? 4 : 1;
    }
    tsc_str_t* out = str_alloc(extra);
    char* p = (char*)out->data;
    size_t pos = 0;
    p[pos++] = '\'';
    for (size_t i = 0; i < arg->len; i++) {
        if (arg->data[i] == '\'') {
            p[pos++] = '\'';
            p[pos++] = '\\';
            p[pos++] = '\'';
            p[pos++] = '\'';
        } else {
            p[pos++] = arg->data[i];
        }
    }
    p[pos++] = '\'';
    return out;
}

tsc_array_t* child_shell_args(const tsc_str_t* command, const tsc_array_t* args) {
    tsc_str_t* joined = (tsc_str_t*)command;
    if (!joined) joined = tsc_str_from_lit("", 0);
    for (size_t i = 0; args && i < args->len; i++) {
        tsc_str_t* arg = TSC_ARR(tsc_str_t*, args, i);
        joined = tsc_str_concat_n(3, joined, tsc_str_from_lit(" ", 1), child_shell_quote_arg(arg));
    }
    tsc_array_t* out = tsc_array_new(sizeof(tsc_str_t*), 2);
    tsc_str_t* flag = tsc_str_from_lit("-c", 2);
    tsc_array_push_raw(out, &flag);
    tsc_array_push_raw(out, &joined);
    return out;
}

tsc_value_t tsc_child_process_spawn_sync(const tsc_str_t* file, const tsc_array_t* args, const tsc_str_t* cwd, const tsc_str_t* input, const tsc_array_t* env, const tsc_str_t* shell, const tsc_str_t* argv0, bool pipe_stdin, bool ignore_stdin, bool capture_stdout, bool capture_stderr, bool inherit_stdout, bool inherit_stderr, bool detached, double uid, double gid, double max_buffer, double timeout_ms, int timeout_signal, bool return_utf8) {
    if (!file) tsc_panic("child_process.spawnSync file required");
    const tsc_str_t* actual_file = file;
    const tsc_array_t* actual_args = args;
    if (shell) {
        actual_file = shell;
        actual_args = child_shell_args(file, args);
    }
    int out_pipe[2];
    int err_pipe[2];
    int exec_err_pipe[2];
    int in_pipe[2] = { -1, -1 };
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        tsc_panic("child_process.spawnSync pipe failed");
    }
    if (pipe(exec_err_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        tsc_panic("child_process.spawnSync exec-error pipe failed");
    }
    int flags = fcntl(exec_err_pipe[1], F_GETFD);
    if (flags >= 0) (void)fcntl(exec_err_pipe[1], F_SETFD, flags | FD_CLOEXEC);
    if (pipe_stdin && pipe(in_pipe) != 0) {
        close(exec_err_pipe[0]);
        close(exec_err_pipe[1]);
        tsc_panic("child_process.spawnSync stdin pipe failed");
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        close(exec_err_pipe[0]);
        close(exec_err_pipe[1]);
        if (pipe_stdin) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        tsc_panic("child_process.spawnSync fork failed");
    }
    if (pid == 0) {
        close(out_pipe[0]);
        close(err_pipe[0]);
        close(exec_err_pipe[0]);
        if (pipe_stdin) close(in_pipe[1]);
        if (ignore_stdin) {
            int null_fd = open("/dev/null", O_RDONLY);
            if (null_fd < 0) _exit(127);
            if (dup2(null_fd, STDIN_FILENO) < 0) _exit(127);
            close(null_fd);
        }
        if (!inherit_stdout && dup2(out_pipe[1], STDOUT_FILENO) < 0) _exit(127);
        if (!inherit_stderr && dup2(err_pipe[1], STDERR_FILENO) < 0) _exit(127);
        if (pipe_stdin && dup2(in_pipe[0], STDIN_FILENO) < 0) _exit(127);
        close(out_pipe[1]);
        close(err_pipe[1]);
        if (pipe_stdin) close(in_pipe[0]);
        if (detached && setsid() < 0) {
            int err = errno;
            tsc_child_report_errno(exec_err_pipe[1], err);
            _exit(127);
        }
        if (cwd) {
            char* cwd_cstr = tsc_child_cstr(cwd);
            if (chdir(cwd_cstr) != 0) {
                int err = errno;
                tsc_child_report_errno(exec_err_pipe[1], err);
                _exit(127);
            }
            free(cwd_cstr);
        }
        child_apply_env(env);
        int id_err = child_apply_ids(uid, gid);
        if (id_err != 0) {
            tsc_child_report_errno(exec_err_pipe[1], id_err);
            _exit(127);
        }

        size_t argc = 1 + (actual_args ? actual_args->len : 0);
        char** argv = (char**)calloc(argc + 1, sizeof(char*));
        if (!argv) _exit(127);
        argv[0] = tsc_child_cstr(argv0 ? argv0 : actual_file);
        for (size_t i = 1; i < argc; i++) {
            tsc_str_t* arg = TSC_ARR(tsc_str_t*, actual_args, i - 1);
            argv[i] = tsc_child_cstr(arg ? arg : tsc_str_from_lit("", 0));
        }
        argv[argc] = NULL;
        char* exec_file = tsc_child_cstr(actual_file);
        execvp(exec_file, argv);
        int err = errno;
        tsc_child_report_errno(exec_err_pipe[1], err);
        _exit(127);
    }

    close(out_pipe[1]);
    close(err_pipe[1]);
    close(exec_err_pipe[1]);
    if (pipe_stdin) {
        close(in_pipe[0]);
        size_t written = 0;
        while (input && written < input->len) {
            ssize_t n = write(in_pipe[1], input->data + written, input->len - written);
            if (n > 0) {
                written += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(in_pipe[1]);
    }
    size_t stdout_len = 0;
    size_t stderr_len = 0;
    size_t stdout_cap = 256;
    size_t stderr_cap = 256;
    uint8_t* stdout_data = (uint8_t*)malloc(stdout_cap);
    uint8_t* stderr_data = (uint8_t*)malloc(stderr_cap);
    if (!stdout_data || !stderr_data) tsc_panic("child_process.spawnSync out of memory");

    struct pollfd fds[2];
    fds[0].fd = out_pipe[0];
    fds[0].events = POLLIN;
    fds[1].fd = err_pipe[0];
    fds[1].events = POLLIN;
    int open_fds = 2;
    bool timed_out = false;
    bool max_buffer_exceeded = false;
    bool killed_for_max_buffer = false;
    size_t max_buffer_len = child_max_buffer_limit(max_buffer);
    int kill_signal = timeout_signal > 0 ? timeout_signal : SIGTERM;
    double deadline = (!isnan(timeout_ms) && !isinf(timeout_ms) && timeout_ms >= 0.0)
        ? child_now_millis() + timeout_ms
        : -1.0;
    while (open_fds > 0) {
        int poll_timeout = -1;
        if (!timed_out && deadline >= 0.0) {
            double remaining = deadline - child_now_millis();
            if (remaining <= 0.0) {
                (void)kill(pid, kill_signal);
                timed_out = true;
            } else if (remaining > (double)INT_MAX) {
                poll_timeout = INT_MAX;
            } else {
                poll_timeout = (int)ceil(remaining);
                if (poll_timeout < 1) poll_timeout = 1;
            }
        }
        int rc = poll(fds, 2, poll_timeout);
        if (rc < 0) {
            if (errno == EINTR) continue;
            free(stdout_data);
            free(stderr_data);
            tsc_panic("child_process.spawnSync poll failed");
        }
        if (rc == 0 && !timed_out && deadline >= 0.0) {
            (void)kill(pid, kill_signal);
            timed_out = true;
            continue;
        }
        for (int i = 0; i < 2; i++) {
            if (fds[i].fd < 0) continue;
            if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
            uint8_t chunk[256];
            ssize_t n = read(fds[i].fd, chunk, sizeof(chunk));
            if (n > 0) {
                if (i == 0) {
                    if (capture_stdout) {
                        child_capture_append_limited(&stdout_data, &stdout_len, &stdout_cap, chunk, (size_t)n, max_buffer_len, &max_buffer_exceeded);
                    }
                } else {
                    if (capture_stderr) {
                        child_capture_append_limited(&stderr_data, &stderr_len, &stderr_cap, chunk, (size_t)n, max_buffer_len, &max_buffer_exceeded);
                    }
                }
                if (max_buffer_exceeded && !killed_for_max_buffer && !timed_out) {
                    (void)kill(pid, SIGTERM);
                    killed_for_max_buffer = true;
                }
            } else if (n == 0) {
                close(fds[i].fd);
                fds[i].fd = -1;
                open_fds--;
            } else if (errno != EINTR) {
                free(stdout_data);
                free(stderr_data);
                tsc_panic("child_process.spawnSync failed while reading output");
            }
        }
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            free(stdout_data);
            free(stderr_data);
            close(exec_err_pipe[0]);
            tsc_panic("child_process.spawnSync wait failed");
        }
    }

    int exec_error = 0;
    for (;;) {
        ssize_t n = read(exec_err_pipe[0], &exec_error, sizeof(exec_error));
        if (n >= 0 || errno != EINTR) break;
    }
    close(exec_err_pipe[0]);

    tsc_value_t status_value = (exec_error || timed_out || max_buffer_exceeded)
        ? tsc_value_null()
        : (WIFEXITED(status) ? tsc_value_num((double)WEXITSTATUS(status)) : tsc_value_null());
    tsc_value_t signal_value = (!exec_error && WIFSIGNALED(status))
        ? tsc_value_string(child_signal_name(WTERMSIG(status)))
        : tsc_value_null();
    tsc_value_t error_value = timed_out
        ? tsc_value_string(tsc_str_from_lit("ETIMEDOUT", 9))
        : (max_buffer_exceeded
            ? tsc_value_string(tsc_str_from_lit("ENOBUFS", 7))
        : (exec_error
            ? tsc_value_string(child_errno_name(exec_error))
            : tsc_value_undefined()));
    tsc_value_t stdin_value = tsc_value_null();
    tsc_value_t stdout_value = capture_stdout
        ? child_capture_value(stdout_data, stdout_len, return_utf8)
        : tsc_value_null();
    tsc_value_t stderr_value = capture_stderr
        ? child_capture_value(stderr_data, stderr_len, return_utf8)
        : tsc_value_null();
    tsc_array_t* output = tsc_array_new(sizeof(tsc_value_t), 3);
    tsc_array_push_raw(output, &stdin_value);
    tsc_array_push_raw(output, &stdout_value);
    tsc_array_push_raw(output, &stderr_value);

    tsc_object_t* out = tsc_object_new();
    tsc_object_set(out, tsc_str_from_lit("status", 6), status_value);
    tsc_object_set(out, tsc_str_from_lit("stdout", 6), stdout_value);
    tsc_object_set(out, tsc_str_from_lit("stderr", 6), stderr_value);
    tsc_object_set(out, tsc_str_from_lit("output", 6), tsc_value_array(output));
    tsc_object_set(out, tsc_str_from_lit("pid", 3), tsc_value_num((double)pid));
    tsc_object_set(out, tsc_str_from_lit("signal", 6), signal_value);
    tsc_object_set(out, tsc_str_from_lit("error", 5), error_value);
    free(stdout_data);
    free(stderr_data);
    return tsc_value_object(out);
}

typedef struct tsc_child_event_target {
    tsc_event_emitter_t* emitter;
    /* Keep the object reachable through a native pointer as well as the
     * NaN-boxed value. Conservative GC cannot treat the boxed payload as a
     * pointer root. */
    tsc_object_t* object;
    tsc_value_t value;
} tsc_child_event_target_t;

typedef struct tsc_child_write_request tsc_child_write_request_t;

#define TSC_CHILD_STREAM_HIGH_WATER_MARK ((size_t)16384)

struct tsc_child_write_request {
    tsc_child_write_request_t* next;
    uint8_t* data;
    size_t len;
    size_t offset;
    tsc_value_t callback;
};

typedef struct tsc_child_stream {
    tsc_child_event_target_t event;
    int fd;
    bool writable;
    bool encoding_utf8;
    bool paused;
    bool ended;
    bool destroyed;
    bool end_requested;
    bool writable_need_drain;
    bool error_emitted;
    bool finish_emitted;
    bool close_emitted;
    size_t writable_length;
    tsc_child_write_request_t* write_head;
    tsc_child_write_request_t* write_tail;
    tsc_value_t end_callback;
    struct tsc_child_pipe_env* pipe;
} tsc_child_stream_t;

typedef struct tsc_child_process_async {
    tsc_child_event_target_t event;
    pid_t pid;
    int exec_error_fd;
    int kill_signal;
    double poll_timer;
    double timeout_timer;
    int status;
    bool exited;
    bool closed;
    bool killed;
    bool spawn_emitted;
    bool error_emitted;
    bool abort_requested;
    tsc_value_t abort_signal;
    void* abort_signal_root;
    tsc_child_stream_t* stdin_stream;
    tsc_child_stream_t* stdout_stream;
    tsc_child_stream_t* stderr_stream;
} tsc_child_process_async_t;

typedef struct tsc_child_listener_env {
    tsc_value_t fn;
    tsc_value_t receiver;
} tsc_child_listener_env_t;

typedef struct tsc_child_pipe_env {
    tsc_child_stream_t* source;
    tsc_value_t destination;
    void* destination_ptr;
    tsc_value_t drain_listener;
    bool end_destination;
    bool drain_listener_registered;
    bool paused_by_pipe;
} tsc_child_pipe_env_t;

static void tsc_child_dynamic_listener(void* env, tsc_event_emitter_t* emitter, tsc_array_t* args) {
    (void)emitter;
    tsc_child_listener_env_t* listener = (tsc_child_listener_env_t*)env;
    (void)tsc_value_apply_function(listener->fn, listener->receiver, tsc_value_array(args));
}

static tsc_value_t tsc_child_event_on_common(tsc_child_event_target_t* target, tsc_value_t this_arg, tsc_array_t* args, bool once) {
    if (!target || !target->emitter || !args || args->len < 2) {
        tsc_throw_str(tsc_str_from_cstr("child_process event method expects event name and listener"));
    }
    tsc_str_t* event = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    tsc_value_t fn = TSC_ARR(tsc_value_t, args, 1);
    if (!event || !tsc_value_is_callable(fn)) {
        tsc_throw_str(tsc_str_from_cstr("child_process event listener must be callable"));
    }
    tsc_child_listener_env_t* listener = (tsc_child_listener_env_t*)TSC_GC_MALLOC(sizeof(tsc_child_listener_env_t));
    listener->fn = fn;
    listener->receiver = target->value;
    tsc_event_emitter_on(target->emitter, event, tsc_child_dynamic_listener, listener, (void*)(uintptr_t)fn, once, false);
    return this_arg;
}

static tsc_value_t tsc_child_event_on(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    return tsc_child_event_on_common((tsc_child_event_target_t*)env, this_arg, args, false);
}

static tsc_value_t tsc_child_event_once(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    return tsc_child_event_on_common((tsc_child_event_target_t*)env, this_arg, args, true);
}

static tsc_value_t tsc_child_event_remove(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_child_event_target_t* target = (tsc_child_event_target_t*)env;
    if (!target || !target->emitter || !args || args->len < 2) {
        tsc_throw_str(tsc_str_from_cstr("child_process removeListener expects event name and listener"));
    }
    tsc_str_t* event = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    tsc_value_t fn = TSC_ARR(tsc_value_t, args, 1);
    if (!event || !tsc_value_is_callable(fn)) {
        tsc_throw_str(tsc_str_from_cstr("child_process listener must be callable"));
    }
    tsc_event_emitter_off(target->emitter, event, tsc_child_dynamic_listener, (void*)(uintptr_t)fn);
    return this_arg;
}

static tsc_value_t tsc_child_event_remove_all(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_child_event_target_t* target = (tsc_child_event_target_t*)env;
    if (!target || !target->emitter) return this_arg;
    tsc_str_t* event = NULL;
    if (args && args->len > 0 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0))) {
        event = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
        if (!event) tsc_throw_str(tsc_str_from_cstr("child_process event name must be a string"));
    }
    tsc_event_emitter_remove_all(target->emitter, event);
    return this_arg;
}

static tsc_value_t tsc_child_event_emit(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_child_event_target_t* target = (tsc_child_event_target_t*)env;
    if (!target || !target->emitter || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("child_process emit expects event name"));
    }
    tsc_str_t* event = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!event) tsc_throw_str(tsc_str_from_cstr("child_process event name must be a string"));
    tsc_array_t* event_args = tsc_array_new(sizeof(tsc_value_t), args->len > 1 ? args->len - 1 : 1);
    for (size_t i = 1; i < args->len; i++) {
        tsc_array_push_value(event_args, TSC_ARR(tsc_value_t, args, i));
    }
    return tsc_value_bool(tsc_event_emitter_emit(target->emitter, event, event_args));
}

static tsc_value_t tsc_child_event_listener_count(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_child_event_target_t* target = (tsc_child_event_target_t*)env;
    if (!target || !target->emitter || !args || args->len < 1) return tsc_value_num(0.0);
    tsc_str_t* event = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!event) tsc_throw_str(tsc_str_from_cstr("child_process event name must be a string"));
    return tsc_value_num(tsc_event_emitter_listener_count(target->emitter, event));
}

static void tsc_child_add_event_methods(tsc_object_t* object, tsc_child_event_target_t* target) {
    tsc_object_set(object, tsc_str_from_lit("on", 2), tsc_value_function_generic_named(tsc_child_event_on, target, 2.0, tsc_str_from_lit("on", 2)));
    tsc_object_set(object, tsc_str_from_lit("addListener", 11), tsc_value_function_generic_named(tsc_child_event_on, target, 2.0, tsc_str_from_lit("addListener", 11)));
    tsc_object_set(object, tsc_str_from_lit("once", 4), tsc_value_function_generic_named(tsc_child_event_once, target, 2.0, tsc_str_from_lit("once", 4)));
    tsc_object_set(object, tsc_str_from_lit("off", 3), tsc_value_function_generic_named(tsc_child_event_remove, target, 2.0, tsc_str_from_lit("off", 3)));
    tsc_object_set(object, tsc_str_from_lit("removeListener", 14), tsc_value_function_generic_named(tsc_child_event_remove, target, 2.0, tsc_str_from_lit("removeListener", 14)));
    tsc_object_set(object, tsc_str_from_lit("removeAllListeners", 18), tsc_value_function_generic_named(tsc_child_event_remove_all, target, 1.0, tsc_str_from_lit("removeAllListeners", 18)));
    tsc_object_set(object, tsc_str_from_lit("emit", 4), tsc_value_function_generic_named(tsc_child_event_emit, target, 1.0, tsc_str_from_lit("emit", 4)));
    tsc_object_set(object, tsc_str_from_lit("listenerCount", 13), tsc_value_function_generic_named(tsc_child_event_listener_count, target, 1.0, tsc_str_from_lit("listenerCount", 13)));
}

static void tsc_child_emit_one_value(tsc_event_emitter_t* emitter, const char* name, tsc_value_t value);

static tsc_value_t tsc_child_stream_set_encoding(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    if (args && args->len > 0) {
        tsc_str_t* encoding = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
        if (!encoding || (!str_lit_eq(encoding, "utf8") && !str_lit_eq(encoding, "utf-8"))) {
            tsc_throw_str(tsc_str_from_cstr("child_process stream only supports utf8 encoding"));
        }
        stream->encoding_utf8 = true;
    }
    return this_arg;
}

static void tsc_child_stream_refresh_props(tsc_child_stream_t* stream) {
    if (!stream || !stream->event.object) return;
    bool readable = !stream->writable && stream->fd >= 0 && !stream->ended && !stream->destroyed;
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("writable", 8),
        tsc_value_bool(stream->writable && !stream->destroyed && !stream->ended)
    );
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("writableEnded", 13),
        tsc_value_bool(stream->ended)
    );
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("writableHighWaterMark", 21),
        tsc_value_num((double)TSC_CHILD_STREAM_HIGH_WATER_MARK)
    );
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("writableLength", 14),
        tsc_value_num((double)stream->writable_length)
    );
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("writableNeedDrain", 17),
        tsc_value_bool(stream->writable_need_drain)
    );
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("destroyed", 9),
        tsc_value_bool(stream->destroyed)
    );
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("readable", 8),
        tsc_value_bool(readable)
    );
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("readableEnded", 13),
        tsc_value_bool(stream->ended)
    );
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("readableFlowing", 15),
        tsc_value_bool(readable && !stream->paused)
    );
    tsc_value_set_prop(
        stream->event.value,
        tsc_str_from_lit("paused", 6),
        tsc_value_bool(stream->paused)
    );
}

static tsc_value_t tsc_child_stream_pause(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    if (stream) {
        stream->paused = true;
        tsc_child_stream_refresh_props(stream);
    }
    return this_arg;
}

static tsc_value_t tsc_child_stream_resume(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    if (stream) {
        stream->paused = false;
        tsc_child_stream_refresh_props(stream);
    }
    return this_arg;
}

static tsc_value_t tsc_child_stream_is_paused(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    return tsc_value_bool(stream && stream->paused);
}

static void tsc_child_stream_invoke_callback_value(tsc_value_t callback, tsc_value_t value) {
    if (!tsc_value_is_callable(callback)) return;
    tsc_array_t* values = tsc_array_new(sizeof(tsc_value_t), 1);
    tsc_array_push_value(values, value);
    (void)tsc_value_apply_function(callback, tsc_value_undefined(), tsc_value_array(values));
}

static void tsc_child_stream_invoke_callback(tsc_value_t callback) {
    tsc_child_stream_invoke_callback_value(callback, tsc_value_undefined());
}

static void tsc_child_stream_emit_error_value(tsc_child_stream_t* stream, tsc_value_t error) {
    if (!stream || stream->error_emitted) return;
    stream->error_emitted = true;
    if (stream->event.emitter) {
        tsc_child_emit_one_value(stream->event.emitter, "error", error);
    }
}

static void tsc_child_stream_emit_error(tsc_child_stream_t* stream, const char* message) {
    tsc_child_stream_emit_error_value(
        stream,
        tsc_value_string(tsc_str_from_cstr(message ? message : "child_process stream error"))
    );
}

static void tsc_child_stream_emit_close(tsc_child_stream_t* stream) {
    if (!stream || stream->close_emitted) return;
    stream->close_emitted = true;
    if (stream->event.emitter) {
        tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
        (void)tsc_event_emitter_emit(stream->event.emitter, tsc_str_from_lit("close", 5), empty);
    }
}

static void tsc_child_stream_emit_drain(tsc_child_stream_t* stream) {
    if (!stream || !stream->writable_need_drain) return;
    stream->writable_need_drain = false;
    tsc_child_stream_refresh_props(stream);
    if (stream->event.emitter) {
        tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
        (void)tsc_event_emitter_emit(stream->event.emitter, tsc_str_from_lit("drain", 5), empty);
    }
}

static void tsc_child_stream_complete_end(tsc_child_stream_t* stream) {
    if (!stream || !stream->end_requested || stream->write_head) return;
    if (stream->fd >= 0) {
        close(stream->fd);
        stream->fd = -1;
    }
    stream->ended = true;
    stream->end_requested = false;
    tsc_child_stream_refresh_props(stream);
    if (!stream->finish_emitted && stream->event.emitter) {
        stream->finish_emitted = true;
        tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
        (void)tsc_event_emitter_emit(stream->event.emitter, tsc_str_from_lit("finish", 6), empty);
    }
    tsc_value_t callback = stream->end_callback;
    stream->end_callback = tsc_value_undefined();
    tsc_child_stream_invoke_callback(callback);
    tsc_child_stream_emit_close(stream);
}

static void tsc_child_stream_close(tsc_child_stream_t* stream, bool emit_error) {
    if (!stream) return;
    if (stream->fd >= 0) {
        close(stream->fd);
        stream->fd = -1;
    }
    stream->ended = true;
    stream->end_requested = false;
    stream->write_head = NULL;
    stream->write_tail = NULL;
    stream->writable_length = 0;
    stream->writable_need_drain = false;
    stream->end_callback = tsc_value_undefined();
    if (emit_error) tsc_child_stream_emit_error(stream, "child_process stdin write failed");
    tsc_child_stream_refresh_props(stream);
    tsc_child_stream_emit_close(stream);
}

static int tsc_child_stream_write_now(
    tsc_child_stream_t* stream,
    const uint8_t* bytes,
    size_t len,
    size_t* written_out
) {
    if (written_out) *written_out = 0;
    if (!stream || stream->fd < 0 || stream->ended || stream->destroyed) return -1;
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(stream->fd, bytes + written, len - written);
        if (n > 0) {
            written += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (written_out) *written_out = written;
            return 0;
        }
        if (written_out) *written_out = written;
        return -1;
    }
    if (written_out) *written_out = written;
    return 1;
}

static void tsc_child_stream_queue_write(
    tsc_child_stream_t* stream,
    const uint8_t* data,
    size_t len,
    tsc_value_t callback
) {
    if (!stream || len == 0) {
        tsc_child_stream_invoke_callback(callback);
        return;
    }
    tsc_child_write_request_t* request = (tsc_child_write_request_t*)TSC_GC_MALLOC(sizeof(tsc_child_write_request_t));
    request->next = NULL;
    request->data = (uint8_t*)TSC_GC_MALLOC_ATOMIC(len);
    memcpy(request->data, data, len);
    request->len = len;
    request->offset = 0;
    request->callback = callback;
    if (stream->write_tail) {
        stream->write_tail->next = request;
    } else {
        stream->write_head = request;
    }
    stream->write_tail = request;
    stream->writable_length += len;
    if (stream->writable_length >= TSC_CHILD_STREAM_HIGH_WATER_MARK) {
        stream->writable_need_drain = true;
    }
    tsc_child_stream_refresh_props(stream);
}

static bool tsc_child_stream_write_value(tsc_child_stream_t* stream, tsc_value_t value, tsc_value_t callback) {
    if (!stream || !stream->writable || stream->fd < 0 || stream->ended || stream->destroyed || stream->end_requested) {
        tsc_child_stream_emit_error(stream, "child_process stdin is not writable");
        return false;
    }
    const char* data = NULL;
    size_t len = 0;
    tsc_str_t* text = value_is_box(value) && value_tag(value) == TSC_VALUE_TAG_STRING
        ? (tsc_str_t*)value_ptr(value)
        : NULL;
    if (text) {
        data = text->data;
        len = text->len;
    } else {
        tsc_buffer_t* buffer = tsc_value_as_buffer(value);
        if (!buffer) tsc_throw_str(tsc_str_from_cstr("child_process stdin.write expects string or Buffer"));
        data = (const char*)buffer->data;
        len = buffer->len;
    }
    if (len == 0) {
        tsc_child_stream_invoke_callback(callback);
        return true;
    }
    if (stream->write_head || len >= TSC_CHILD_STREAM_HIGH_WATER_MARK) {
        tsc_child_stream_queue_write(stream, (const uint8_t*)data, len, callback);
        return !stream->writable_need_drain;
    }
    size_t written = 0;
    int status = tsc_child_stream_write_now(stream, (const uint8_t*)data, len, &written);
    if (status < 0) {
        tsc_child_stream_close(stream, true);
        return false;
    }
    if (written == len) {
        tsc_child_stream_invoke_callback(callback);
        tsc_child_stream_refresh_props(stream);
        return true;
    }
    tsc_child_stream_queue_write(stream, (const uint8_t*)data + written, len - written, callback);
    return !stream->writable_need_drain;
}

static void tsc_child_stream_flush_writes(tsc_child_stream_t* stream) {
    if (!stream || !stream->writable || stream->ended || stream->destroyed || stream->fd < 0) return;
    while (stream->write_head) {
        tsc_child_write_request_t* request = stream->write_head;
        size_t written = 0;
        int status = tsc_child_stream_write_now(stream, request->data + request->offset, request->len - request->offset, &written);
        request->offset += written;
        if (stream->writable_length >= written) {
            stream->writable_length -= written;
        } else {
            stream->writable_length = 0;
        }
        tsc_child_stream_refresh_props(stream);
        if (status < 0) {
            tsc_child_stream_close(stream, true);
            return;
        }
        if (request->offset < request->len) return;
        stream->write_head = request->next;
        if (!stream->write_head) stream->write_tail = NULL;
        request->next = NULL;
        tsc_value_t callback = request->callback;
        request->callback = tsc_value_undefined();
        tsc_child_stream_invoke_callback(callback);
        if (stream->destroyed || stream->ended) return;
    }
    if (stream->end_requested) tsc_child_stream_complete_end(stream);
    if (stream->destroyed) return;
    tsc_child_stream_emit_drain(stream);
    if (stream->ended) return;
    tsc_child_stream_refresh_props(stream);
}

static tsc_value_t tsc_child_stream_write(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    if (!stream || !stream->writable || !args || args->len < 1) return tsc_value_bool(false);
    tsc_value_t value = TSC_ARR(tsc_value_t, args, 0);
    tsc_value_t callback = args->len > 1 ? TSC_ARR(tsc_value_t, args, 1) : tsc_value_undefined();
    if (!tsc_value_is_undefined(callback) && !tsc_value_is_nullish(callback) && !tsc_value_is_callable(callback)) {
        tsc_throw_str(tsc_str_from_cstr("child_process stdin.write callback must be callable"));
    }
    return tsc_value_bool(tsc_child_stream_write_value(stream, value, callback));
}

static tsc_value_t tsc_child_stream_end(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    tsc_value_t first = args && args->len > 0 ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
    bool first_is_data = (value_is_box(first) && value_tag(first) == TSC_VALUE_TAG_STRING) || tsc_util_types_is_typed_array(first);
    tsc_value_t callback = first_is_data
        ? (args && args->len > 1 ? TSC_ARR(tsc_value_t, args, 1) : tsc_value_undefined())
        : first;
    if (!tsc_value_is_undefined(callback) && !tsc_value_is_nullish(callback) && !tsc_value_is_callable(callback)) {
        tsc_throw_str(tsc_str_from_cstr("child_process stdin.end callback must be callable"));
    }
    if (!stream || stream->ended || stream->destroyed) {
        tsc_child_stream_invoke_callback(callback);
        return this_arg;
    }
    if (first_is_data) {
        (void)tsc_child_stream_write_value(stream, first, tsc_value_undefined());
    }
    stream->end_requested = true;
    stream->end_callback = callback;
    if (!stream->write_head) tsc_child_stream_complete_end(stream);
    tsc_child_stream_refresh_props(stream);
    return this_arg;
}

static tsc_value_t tsc_child_stream_destroy(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    tsc_value_t error = tsc_value_undefined();
    tsc_value_t callback = tsc_value_undefined();
    if (args && args->len > 0) {
        tsc_value_t first = TSC_ARR(tsc_value_t, args, 0);
        if (tsc_value_is_callable(first)) {
            callback = first;
        } else {
            error = first;
            if (args->len > 1) callback = TSC_ARR(tsc_value_t, args, 1);
        }
    }
    if (!tsc_value_is_undefined(callback) && !tsc_value_is_nullish(callback) && !tsc_value_is_callable(callback)) {
        tsc_throw_str(tsc_str_from_cstr("child_process stream.destroy callback must be callable"));
    }
    bool has_error = !tsc_value_is_nullish(error);
    if (!stream || stream->destroyed) {
        tsc_child_stream_invoke_callback_value(callback, has_error ? error : tsc_value_undefined());
        return this_arg;
    }
    stream->destroyed = true;
    if (has_error) {
        tsc_child_stream_emit_error_value(stream, error);
    }
    tsc_child_stream_close(stream, false);
    tsc_child_stream_invoke_callback_value(callback, has_error ? error : tsc_value_undefined());
    return this_arg;
}

static tsc_value_t tsc_child_process_kill(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_child_process_async_t* child = (tsc_child_process_async_t*)env;
    int signal = child ? child->kill_signal : SIGTERM;
    if (args && args->len > 0 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0))) {
        tsc_value_t value = TSC_ARR(tsc_value_t, args, 0);
        if (tsc_value_number_is_integer(value)) {
            signal = (int)tsc_value_as_num(value);
        } else {
            tsc_str_t* name = tsc_value_as_string(value);
            if (!name) tsc_throw_str(tsc_str_from_cstr("child_process.kill signal must be a number or string"));
            signal = tsc_posix_signal_number(name);
        }
    }
    if (!child || child->exited || child->pid <= 0) return tsc_value_bool(false);
    if (kill(child->pid, signal) == 0) {
        child->killed = true;
        tsc_value_set_prop(child->event.value, tsc_str_from_lit("killed", 6), tsc_value_bool(true));
        return tsc_value_bool(true);
    }
    return tsc_value_bool(false);
}

static void tsc_child_process_timeout(void* env) {
    tsc_child_process_async_t* child = (tsc_child_process_async_t*)env;
    if (!child) return;
    child->timeout_timer = 0.0;
    if (child->closed || child->exited || child->pid <= 0) return;
    if (kill(child->pid, child->kill_signal) == 0) {
        child->killed = true;
        tsc_value_set_prop(child->event.value, tsc_str_from_lit("killed", 6), tsc_value_bool(true));
    }
}

static void tsc_child_process_abort(void* env) {
    tsc_child_process_async_t* child = (tsc_child_process_async_t*)env;
    if (!child || child->closed || child->exited) return;
    child->abort_requested = true;
    if (child->pid > 0 && !child->killed && kill(child->pid, child->kill_signal) == 0) {
        child->killed = true;
        tsc_value_set_prop(child->event.value, tsc_str_from_lit("killed", 6), tsc_value_bool(true));
    }
}

static tsc_value_t tsc_child_process_ref(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_child_process_async_t* child = (tsc_child_process_async_t*)env;
    if (child) {
        tsc_ref_timeout(child->poll_timer);
        tsc_ref_timeout(child->timeout_timer);
    }
    return this_arg;
}

static tsc_value_t tsc_child_process_unref(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_child_process_async_t* child = (tsc_child_process_async_t*)env;
    if (child) {
        tsc_unref_timeout(child->poll_timer);
        tsc_unref_timeout(child->timeout_timer);
    }
    return this_arg;
}

static void tsc_child_emit_spawn(void* env) {
    tsc_child_process_async_t* child = (tsc_child_process_async_t*)env;
    if (!child || child->spawn_emitted) return;
    child->spawn_emitted = true;
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(child->event.emitter, tsc_str_from_lit("spawn", 5), empty);
}

static void tsc_child_emit_one_value(tsc_event_emitter_t* emitter, const char* name, tsc_value_t value) {
    tsc_array_t* args = tsc_array_new(sizeof(tsc_value_t), 1);
    tsc_array_push_value(args, value);
    (void)tsc_event_emitter_emit(emitter, tsc_str_from_cstr(name), args);
}

static tsc_value_t tsc_child_process_abort_reason(const tsc_child_process_async_t* child) {
    if (!child || tsc_value_is_nullish(child->abort_signal)) {
        return tsc_abort_error_value();
    }
    tsc_value_t reason = tsc_value_get_prop(child->abort_signal, tsc_str_from_lit("reason", 6));
    return tsc_value_is_undefined(reason) ? tsc_abort_error_value() : reason;
}

static tsc_value_t tsc_child_stream_value_from_bytes(tsc_child_stream_t* stream, const uint8_t* data, size_t len) {
    if (stream->encoding_utf8) {
        return tsc_value_string(child_capture_string(data, len));
    }
    tsc_buffer_t* buffer = tsc_buffer_alloc((double)len, 0);
    memcpy(buffer->data, data, len);
    return tsc_value_buffer(buffer);
}

static void tsc_child_stream_mark_eof(tsc_child_stream_t* stream) {
    if (!stream || stream->ended) return;
    if (stream->fd >= 0) {
        close(stream->fd);
        stream->fd = -1;
    }
    stream->ended = true;
    tsc_child_stream_refresh_props(stream);
    if (stream->event.emitter) {
        tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
        (void)tsc_event_emitter_emit(stream->event.emitter, tsc_str_from_lit("end", 3), empty);
    }
    tsc_child_stream_emit_close(stream);
}

static void tsc_child_stream_mark_read_error(tsc_child_stream_t* stream) {
    if (!stream || stream->ended) return;
    if (stream->fd >= 0) {
        close(stream->fd);
        stream->fd = -1;
    }
    stream->ended = true;
    tsc_child_stream_refresh_props(stream);
    tsc_child_stream_emit_error(stream, "child_process stream read failed");
    tsc_child_stream_emit_close(stream);
}

static size_t tsc_child_stream_read_limit(tsc_array_t* args) {
    if (!args || args->len == 0 || tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0))) {
        return 4096;
    }
    tsc_value_t value = TSC_ARR(tsc_value_t, args, 0);
    if (!tsc_value_number_is_integer(value)) {
        tsc_throw_str(tsc_str_from_cstr("child_process stream.read size must be a non-negative integer"));
    }
    double size = tsc_value_as_num(value);
    if (size < 0.0 || size > 65536.0) {
        tsc_throw_str(tsc_str_from_cstr("child_process stream.read size must be between 0 and 65536"));
    }
    return (size_t)size;
}

static tsc_value_t tsc_child_stream_read_one(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    if (!stream || stream->writable || stream->fd < 0 || stream->ended) return tsc_value_null();
    size_t limit = tsc_child_stream_read_limit(args);
    if (limit == 0) return tsc_value_null();
    uint8_t chunk[65536];
    for (;;) {
        ssize_t n = read(stream->fd, chunk, limit);
        if (n > 0) return tsc_child_stream_value_from_bytes(stream, chunk, (size_t)n);
        if (n == 0) {
            tsc_child_stream_mark_eof(stream);
            return tsc_value_null();
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return tsc_value_null();
        tsc_child_stream_mark_read_error(stream);
        return tsc_value_null();
    }
}

static void tsc_child_stream_read(tsc_child_stream_t* stream) {
    if (!stream || stream->fd < 0 || stream->ended || stream->paused) return;
    for (;;) {
        uint8_t chunk[4096];
        ssize_t n = read(stream->fd, chunk, sizeof(chunk));
        if (n > 0) {
            tsc_child_emit_one_value(stream->event.emitter, "data", tsc_child_stream_value_from_bytes(stream, chunk, (size_t)n));
            if (stream->paused) return;
            continue;
        }
        if (n == 0) {
            tsc_child_stream_mark_eof(stream);
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        tsc_child_stream_mark_read_error(stream);
        return;
    }
}

static void tsc_child_pipe_data_listener(void* env, tsc_event_emitter_t* emitter, tsc_array_t* args) {
    (void)emitter;
    tsc_child_pipe_env_t* pipe = (tsc_child_pipe_env_t*)env;
    if (!pipe || !args || args->len < 1) return;
    tsc_value_t write = tsc_value_get_prop(pipe->destination, tsc_str_from_lit("write", 5));
    if (!tsc_value_is_callable(write)) {
        tsc_throw_str(tsc_str_from_cstr("child_process stream pipe destination must have a write method"));
    }
    tsc_array_t* write_args = tsc_array_new(sizeof(tsc_value_t), 1);
    tsc_array_push_value(write_args, TSC_ARR(tsc_value_t, args, 0));
    tsc_value_t accepted = tsc_value_apply_function(write, pipe->destination, tsc_value_array(write_args));
    if (pipe->source && pipe->drain_listener_registered && tsc_value_eq(accepted, tsc_value_bool(false))) {
        pipe->source->paused = true;
        pipe->paused_by_pipe = true;
        tsc_child_stream_refresh_props(pipe->source);
    }
}

static void tsc_child_pipe_end_listener(void* env, tsc_event_emitter_t* emitter, tsc_array_t* args) {
    (void)emitter;
    (void)args;
    tsc_child_pipe_env_t* pipe = (tsc_child_pipe_env_t*)env;
    if (!pipe || !pipe->end_destination) return;
    tsc_value_t end = tsc_value_get_prop(pipe->destination, tsc_str_from_lit("end", 3));
    if (!tsc_value_is_callable(end)) return;
    tsc_array_t* end_args = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_value_apply_function(end, pipe->destination, tsc_value_array(end_args));
}

static tsc_value_t tsc_child_pipe_drain_listener(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_child_pipe_env_t* pipe = (tsc_child_pipe_env_t*)env;
    if (pipe && pipe->source && pipe->paused_by_pipe) {
        pipe->source->paused = false;
        pipe->paused_by_pipe = false;
        tsc_child_stream_refresh_props(pipe->source);
    }
    return tsc_value_undefined();
}

static void tsc_child_stream_unpipe_internal(tsc_child_stream_t* stream, tsc_value_t destination) {
    if (!stream || !stream->pipe) return;
    tsc_child_pipe_env_t* pipe = stream->pipe;
    if (!tsc_value_is_nullish(destination) && !tsc_value_eq(destination, pipe->destination)) return;
    tsc_event_emitter_off(
        stream->event.emitter,
        tsc_str_from_lit("data", 4),
        tsc_child_pipe_data_listener,
        pipe
    );
    tsc_event_emitter_off(
        stream->event.emitter,
        tsc_str_from_lit("end", 3),
        tsc_child_pipe_end_listener,
        pipe
    );
    if (pipe->drain_listener_registered) {
        tsc_value_t off = tsc_value_get_prop(pipe->destination, tsc_str_from_lit("off", 3));
        if (!tsc_value_is_callable(off)) {
            off = tsc_value_get_prop(pipe->destination, tsc_str_from_lit("removeListener", 14));
        }
        if (tsc_value_is_callable(off)) {
            tsc_array_t* off_args = tsc_array_new(sizeof(tsc_value_t), 2);
            tsc_array_push_value(off_args, tsc_value_string(tsc_str_from_lit("drain", 5)));
            tsc_array_push_value(off_args, pipe->drain_listener);
            (void)tsc_value_apply_function(off, pipe->destination, tsc_value_array(off_args));
        }
    }
    if (pipe->source && pipe->paused_by_pipe) {
        pipe->source->paused = false;
        tsc_child_stream_refresh_props(pipe->source);
    }
    pipe->source = NULL;
    stream->pipe = NULL;
}

static tsc_value_t tsc_child_stream_pipe(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    if (!stream || stream->writable || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("child_process readable stream.pipe destination required"));
    }
    tsc_value_t destination = TSC_ARR(tsc_value_t, args, 0);
    if (!tsc_value_is_object(destination)) {
        tsc_throw_str(tsc_str_from_cstr("child_process stream.pipe destination must be an object"));
    }
    tsc_value_t write = tsc_value_get_prop(destination, tsc_str_from_lit("write", 5));
    if (!tsc_value_is_callable(write)) {
        tsc_throw_str(tsc_str_from_cstr("child_process stream.pipe destination must have a write method"));
    }
    bool end_destination = true;
    if (args->len > 1 && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 1))) {
        tsc_value_t options = TSC_ARR(tsc_value_t, args, 1);
        if (tsc_value_is_object(options)) {
            tsc_value_t end = tsc_value_get_prop(options, tsc_str_from_lit("end", 3));
            if (!tsc_value_is_undefined(end) && !tsc_value_is_nullish(end)) {
                end_destination = tsc_value_is_truthy(end);
            }
        }
    }
    if (end_destination) {
        tsc_value_t end = tsc_value_get_prop(destination, tsc_str_from_lit("end", 3));
        if (!tsc_value_is_callable(end)) {
            tsc_throw_str(tsc_str_from_cstr("child_process stream.pipe destination must have an end method"));
        }
    }
    tsc_child_stream_unpipe_internal(stream, tsc_value_undefined());
    tsc_child_pipe_env_t* pipe = (tsc_child_pipe_env_t*)TSC_GC_MALLOC(sizeof(tsc_child_pipe_env_t));
    memset(pipe, 0, sizeof(*pipe));
    pipe->source = stream;
    pipe->destination = destination;
    pipe->destination_ptr = value_is_box(destination) ? value_ptr(destination) : NULL;
    pipe->drain_listener = tsc_value_undefined();
    pipe->end_destination = end_destination;

    tsc_value_t on = tsc_value_get_prop(destination, tsc_str_from_lit("on", 2));
    if (tsc_value_is_callable(on)) {
        pipe->drain_listener = tsc_value_function_generic_named(
            tsc_child_pipe_drain_listener,
            pipe,
            0.0,
            tsc_str_from_lit("drain", 5)
        );
        tsc_array_t* on_args = tsc_array_new(sizeof(tsc_value_t), 2);
        tsc_array_push_value(on_args, tsc_value_string(tsc_str_from_lit("drain", 5)));
        tsc_array_push_value(on_args, pipe->drain_listener);
        (void)tsc_value_apply_function(on, destination, tsc_value_array(on_args));
        pipe->drain_listener_registered = true;
    }
    stream->pipe = pipe;
    tsc_event_emitter_on(
        stream->event.emitter,
        tsc_str_from_lit("data", 4),
        tsc_child_pipe_data_listener,
        pipe,
        pipe,
        false,
        false
    );
    if (end_destination) {
        tsc_event_emitter_on(
            stream->event.emitter,
            tsc_str_from_lit("end", 3),
            tsc_child_pipe_end_listener,
            pipe,
            pipe,
            false,
            false
        );
        if (stream->ended) tsc_child_pipe_end_listener(pipe, NULL, NULL);
    }
    return destination;
}

static tsc_value_t tsc_child_stream_unpipe(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_child_stream_t* stream = (tsc_child_stream_t*)env;
    tsc_value_t destination = tsc_value_undefined();
    if (args && args->len > 0) destination = TSC_ARR(tsc_value_t, args, 0);
    tsc_child_stream_unpipe_internal(stream, destination);
    return this_arg;
}

static bool tsc_child_exec_error_closed_or_reported(tsc_child_process_async_t* child) {
    if (!child || child->exec_error_fd < 0) return true;
    int error = 0;
    for (;;) {
        ssize_t n = read(child->exec_error_fd, &error, sizeof(error));
        if (n == (ssize_t)sizeof(error)) {
            close(child->exec_error_fd);
            child->exec_error_fd = -1;
            if (!child->error_emitted) {
                child->error_emitted = true;
                tsc_child_emit_one_value(child->event.emitter, "error", tsc_value_string(child_errno_name(error)));
            }
            return true;
        }
        if (n == 0) {
            close(child->exec_error_fd);
            child->exec_error_fd = -1;
            return true;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
        close(child->exec_error_fd);
        child->exec_error_fd = -1;
        return true;
    }
}

static void tsc_child_process_poll(void* env) {
    tsc_child_process_async_t* child = (tsc_child_process_async_t*)env;
    if (!child || child->closed) return;
    bool exec_ready = tsc_child_exec_error_closed_or_reported(child);
    if (!exec_ready) return;
    if (child->abort_requested && !child->error_emitted) {
        child->error_emitted = true;
        tsc_child_emit_one_value(child->event.emitter, "error", tsc_child_process_abort_reason(child));
    }
    if (!child->error_emitted) tsc_child_emit_spawn(child);
    tsc_child_stream_flush_writes(child->stdin_stream);
    tsc_child_stream_read(child->stdout_stream);
    tsc_child_stream_read(child->stderr_stream);
    if (!child->exited) {
        int status = 0;
        pid_t result = waitpid(child->pid, &status, WNOHANG);
        if (result == child->pid) {
            child->status = status;
            child->exited = true;
        } else if (result < 0 && errno != EINTR) {
            child->status = 0;
            child->exited = true;
        }
    }
    if (!child->exited || child->exec_error_fd >= 0 ||
        (child->stdout_stream && !child->stdout_stream->ended) ||
        (child->stderr_stream && !child->stderr_stream->ended)) return;

    tsc_child_stream_close(child->stdin_stream, false);
    tsc_clear_timeout(child->poll_timer);
    child->poll_timer = 0.0;
    if (child->timeout_timer > 0.0) {
        tsc_clear_timeout(child->timeout_timer);
        child->timeout_timer = 0.0;
    }
    child->closed = true;
    tsc_value_t code = tsc_value_null();
    tsc_value_t signal = tsc_value_null();
    if (WIFEXITED(child->status)) {
        code = tsc_value_num((double)WEXITSTATUS(child->status));
    } else if (WIFSIGNALED(child->status)) {
        signal = tsc_value_string(child_signal_name(WTERMSIG(child->status)));
    }
    tsc_value_set_prop(child->event.value, tsc_str_from_lit("exitCode", 8), code);
    tsc_value_set_prop(child->event.value, tsc_str_from_lit("signalCode", 10), signal);
    tsc_array_t* lifecycle = tsc_array_new(sizeof(tsc_value_t), 2);
    tsc_array_push_value(lifecycle, code);
    tsc_array_push_value(lifecycle, signal);
    (void)tsc_event_emitter_emit(child->event.emitter, tsc_str_from_lit("exit", 4), lifecycle);
    (void)tsc_event_emitter_emit(child->event.emitter, tsc_str_from_lit("close", 5), lifecycle);
}

static void tsc_child_set_stream_methods(tsc_object_t* object, tsc_child_stream_t* stream) {
    tsc_child_add_event_methods(object, &stream->event);
    tsc_object_set(object, tsc_str_from_lit("setEncoding", 11), tsc_value_function_generic_named(tsc_child_stream_set_encoding, stream, 1.0, tsc_str_from_lit("setEncoding", 11)));
    tsc_object_set(object, tsc_str_from_lit("pause", 5), tsc_value_function_generic_named(tsc_child_stream_pause, stream, 0.0, tsc_str_from_lit("pause", 5)));
    tsc_object_set(object, tsc_str_from_lit("resume", 6), tsc_value_function_generic_named(tsc_child_stream_resume, stream, 0.0, tsc_str_from_lit("resume", 6)));
    tsc_object_set(object, tsc_str_from_lit("isPaused", 8), tsc_value_function_generic_named(tsc_child_stream_is_paused, stream, 0.0, tsc_str_from_lit("isPaused", 8)));
    tsc_object_set(object, tsc_str_from_lit("destroy", 7), tsc_value_function_generic_named(tsc_child_stream_destroy, stream, 0.0, tsc_str_from_lit("destroy", 7)));
    if (!stream->writable) {
        tsc_object_set(object, tsc_str_from_lit("pipe", 4), tsc_value_function_generic_named(tsc_child_stream_pipe, stream, 1.0, tsc_str_from_lit("pipe", 4)));
        tsc_object_set(object, tsc_str_from_lit("unpipe", 6), tsc_value_function_generic_named(tsc_child_stream_unpipe, stream, 1.0, tsc_str_from_lit("unpipe", 6)));
        tsc_object_set(object, tsc_str_from_lit("read", 4), tsc_value_function_generic_named(tsc_child_stream_read_one, stream, 1.0, tsc_str_from_lit("read", 4)));
    }
    if (stream->writable) {
        tsc_object_set(object, tsc_str_from_lit("write", 5), tsc_value_function_generic_named(tsc_child_stream_write, stream, 2.0, tsc_str_from_lit("write", 5)));
        tsc_object_set(object, tsc_str_from_lit("end", 3), tsc_value_function_generic_named(tsc_child_stream_end, stream, 1.0, tsc_str_from_lit("end", 3)));
    }
    tsc_child_stream_refresh_props(stream);
}

static void tsc_child_close_parent_pipe(int pair[2], int keep) {
    if (pair[0] >= 0 && pair[0] != keep) close(pair[0]);
    if (pair[1] >= 0 && pair[1] != keep) close(pair[1]);
}

static void tsc_child_report_setup_error(int fd) {
    int error = errno;
    tsc_child_report_errno(fd, error);
    _exit(127);
}

tsc_value_t tsc_child_process_spawn(const tsc_str_t* file, const tsc_array_t* args, const tsc_str_t* cwd, const tsc_array_t* env, const tsc_str_t* shell, const tsc_str_t* argv0, bool pipe_stdin, bool ignore_stdin, bool pipe_stdout, bool ignore_stdout, bool inherit_stdout, bool pipe_stderr, bool ignore_stderr, bool inherit_stderr, bool detached, double uid, double gid, double timeout_ms, int kill_signal, tsc_value_t abort_signal) {
    if (!file) tsc_panic("child_process.spawn file required");
    const tsc_str_t* actual_file = file;
    const tsc_array_t* actual_args = args;
    if (shell) {
        actual_file = shell;
        actual_args = child_shell_args(file, args);
    }
    int in_pipe[2] = { -1, -1 };
    int out_pipe[2] = { -1, -1 };
    int err_pipe[2] = { -1, -1 };
    int exec_err_pipe[2] = { -1, -1 };
    if ((pipe_stdin && pipe(in_pipe) != 0) || (pipe_stdout && pipe(out_pipe) != 0) || (pipe_stderr && pipe(err_pipe) != 0) || pipe(exec_err_pipe) != 0) {
        tsc_child_close_parent_pipe(in_pipe, -1);
        tsc_child_close_parent_pipe(out_pipe, -1);
        tsc_child_close_parent_pipe(err_pipe, -1);
        tsc_child_close_parent_pipe(exec_err_pipe, -1);
        tsc_throw_str(tsc_str_from_cstr("child_process.spawn pipe failed"));
    }
    int flags = fcntl(exec_err_pipe[1], F_GETFD);
    if (flags >= 0) (void)fcntl(exec_err_pipe[1], F_SETFD, flags | FD_CLOEXEC);
    pid_t pid = fork();
    if (pid < 0) {
        tsc_child_close_parent_pipe(in_pipe, -1);
        tsc_child_close_parent_pipe(out_pipe, -1);
        tsc_child_close_parent_pipe(err_pipe, -1);
        tsc_child_close_parent_pipe(exec_err_pipe, -1);
        tsc_throw_str(tsc_str_from_cstr("child_process.spawn fork failed"));
    }
    if (pid == 0) {
        close(exec_err_pipe[0]);
        if (pipe_stdin) {
            close(in_pipe[1]);
            if (dup2(in_pipe[0], STDIN_FILENO) < 0) tsc_child_report_setup_error(exec_err_pipe[1]);
            close(in_pipe[0]);
        } else if (ignore_stdin) {
            int null_fd = open("/dev/null", O_RDONLY);
            if (null_fd < 0) tsc_child_report_setup_error(exec_err_pipe[1]);
            if (dup2(null_fd, STDIN_FILENO) < 0) tsc_child_report_setup_error(exec_err_pipe[1]);
            close(null_fd);
        }
        if (pipe_stdout) {
            close(out_pipe[0]);
            if (dup2(out_pipe[1], STDOUT_FILENO) < 0) tsc_child_report_setup_error(exec_err_pipe[1]);
            close(out_pipe[1]);
        } else if (ignore_stdout) {
            int null_fd = open("/dev/null", O_WRONLY);
            if (null_fd < 0) tsc_child_report_setup_error(exec_err_pipe[1]);
            if (dup2(null_fd, STDOUT_FILENO) < 0) tsc_child_report_setup_error(exec_err_pipe[1]);
            close(null_fd);
        }
        if (pipe_stderr) {
            close(err_pipe[0]);
            if (dup2(err_pipe[1], STDERR_FILENO) < 0) tsc_child_report_setup_error(exec_err_pipe[1]);
            close(err_pipe[1]);
        } else if (ignore_stderr) {
            int null_fd = open("/dev/null", O_WRONLY);
            if (null_fd < 0) tsc_child_report_setup_error(exec_err_pipe[1]);
            if (dup2(null_fd, STDERR_FILENO) < 0) tsc_child_report_setup_error(exec_err_pipe[1]);
            close(null_fd);
        }
        if (detached && setsid() < 0) {
            int error = errno;
            tsc_child_report_errno(exec_err_pipe[1], error);
            _exit(127);
        }
        if (cwd) {
            char* cwd_cstr = tsc_child_cstr(cwd);
            if (chdir(cwd_cstr) != 0) {
                int error = errno;
                tsc_child_report_errno(exec_err_pipe[1], error);
                _exit(127);
            }
            free(cwd_cstr);
        }
        child_apply_env(env);
        int id_err = child_apply_ids(uid, gid);
        if (id_err != 0) {
            tsc_child_report_errno(exec_err_pipe[1], id_err);
            _exit(127);
        }
        size_t argc = 1 + (actual_args ? actual_args->len : 0);
        char** argv = (char**)calloc(argc + 1, sizeof(char*));
        if (!argv) {
            errno = ENOMEM;
            tsc_child_report_setup_error(exec_err_pipe[1]);
        }
        argv[0] = tsc_child_cstr(argv0 ? argv0 : actual_file);
        for (size_t i = 1; i < argc; i++) {
            tsc_str_t* arg = TSC_ARR(tsc_str_t*, actual_args, i - 1);
            argv[i] = tsc_child_cstr(arg ? arg : tsc_str_from_lit("", 0));
        }
        argv[argc] = NULL;
        char* exec_file = tsc_child_cstr(actual_file);
        execvp(exec_file, argv);
        int error = errno;
        tsc_child_report_errno(exec_err_pipe[1], error);
        _exit(127);
    }

    close(exec_err_pipe[1]);
    if (pipe_stdin) close(in_pipe[0]);
    if (pipe_stdout) close(out_pipe[1]);
    if (pipe_stderr) close(err_pipe[1]);
    if (fcntl(exec_err_pipe[0], F_SETFL, O_NONBLOCK) < 0) { /* best effort */ }
    if (pipe_stdin) (void)fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
    if (pipe_stdout) (void)fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    if (pipe_stderr) (void)fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
#ifdef SIGPIPE
    (void)signal(SIGPIPE, SIG_IGN);
#endif

    tsc_child_process_async_t* child = (tsc_child_process_async_t*)TSC_GC_MALLOC(sizeof(tsc_child_process_async_t));
    memset(child, 0, sizeof(*child));
    child->event.emitter = tsc_event_emitter_new();
    child->pid = pid;
    child->exec_error_fd = exec_err_pipe[0];
    child->kill_signal = kill_signal > 0 ? kill_signal : SIGTERM;
    child->abort_signal = abort_signal;
    child->abort_signal_root = (value_is_box(abort_signal) && value_tag(abort_signal) == TSC_VALUE_TAG_OBJECT)
        ? value_ptr(abort_signal)
        : NULL;
    child->status = 0;
    child->stdin_stream = (tsc_child_stream_t*)TSC_GC_MALLOC(sizeof(tsc_child_stream_t));
    child->stdout_stream = (tsc_child_stream_t*)TSC_GC_MALLOC(sizeof(tsc_child_stream_t));
    child->stderr_stream = (tsc_child_stream_t*)TSC_GC_MALLOC(sizeof(tsc_child_stream_t));
    memset(child->stdin_stream, 0, sizeof(*child->stdin_stream));
    memset(child->stdout_stream, 0, sizeof(*child->stdout_stream));
    memset(child->stderr_stream, 0, sizeof(*child->stderr_stream));
    child->stdin_stream->event.emitter = tsc_event_emitter_new();
    child->stdout_stream->event.emitter = tsc_event_emitter_new();
    child->stderr_stream->event.emitter = tsc_event_emitter_new();
    child->stdin_stream->fd = pipe_stdin ? in_pipe[1] : -1;
    child->stdout_stream->fd = pipe_stdout ? out_pipe[0] : -1;
    child->stderr_stream->fd = pipe_stderr ? err_pipe[0] : -1;
    child->stdin_stream->writable = pipe_stdin;
    child->stdout_stream->writable = false;
    child->stderr_stream->writable = false;
    child->stdin_stream->ended = !pipe_stdin;
    child->stdout_stream->ended = !pipe_stdout;
    child->stderr_stream->ended = !pipe_stderr;
    child->stdin_stream->end_callback = tsc_value_undefined();
    child->stdout_stream->end_callback = tsc_value_undefined();
    child->stderr_stream->end_callback = tsc_value_undefined();

    tsc_object_t* object = tsc_object_new();
    child->event.object = object;
    child->event.value = tsc_value_object(object);
    child->stdin_stream->event.value = tsc_value_undefined();
    child->stdout_stream->event.value = tsc_value_undefined();
    child->stderr_stream->event.value = tsc_value_undefined();
    tsc_array_t* spawnargs = tsc_array_new(sizeof(tsc_value_t), (args ? args->len : 0) + 1);
    tsc_array_push_value(spawnargs, tsc_value_string((tsc_str_t*)file));
    for (size_t i = 0; args && i < args->len; i++) {
        tsc_str_t* arg = TSC_ARR(tsc_str_t*, args, i);
        tsc_array_push_value(spawnargs, tsc_value_string(arg ? arg : tsc_str_from_lit("", 0)));
    }
    tsc_child_add_event_methods(object, &child->event);
    tsc_object_set(object, tsc_str_from_lit("pid", 3), tsc_value_num((double)pid));
    tsc_object_set(object, tsc_str_from_lit("spawnfile", 9), tsc_value_string((tsc_str_t*)file));
    tsc_object_set(object, tsc_str_from_lit("spawnargs", 9), tsc_value_array(spawnargs));
    tsc_object_set(object, tsc_str_from_lit("exitCode", 8), tsc_value_null());
    tsc_object_set(object, tsc_str_from_lit("signalCode", 10), tsc_value_null());
    tsc_object_set(object, tsc_str_from_lit("killed", 6), tsc_value_bool(false));
    tsc_object_set(object, tsc_str_from_lit("connected", 9), tsc_value_bool(false));
    tsc_object_set(object, tsc_str_from_lit("kill", 4), tsc_value_function_generic_named(tsc_child_process_kill, child, 1.0, tsc_str_from_lit("kill", 4)));
    tsc_object_set(object, tsc_str_from_lit("ref", 3), tsc_value_function_generic_named(tsc_child_process_ref, child, 0.0, tsc_str_from_lit("ref", 3)));
    tsc_object_set(object, tsc_str_from_lit("unref", 5), tsc_value_function_generic_named(tsc_child_process_unref, child, 0.0, tsc_str_from_lit("unref", 5)));
    tsc_value_t stdin_value = tsc_value_null();
    tsc_value_t stdout_value = tsc_value_null();
    tsc_value_t stderr_value = tsc_value_null();
    if (pipe_stdin) {
        tsc_object_t* stream = tsc_object_new();
        child->stdin_stream->event.object = stream;
        child->stdin_stream->event.value = tsc_value_object(stream);
        tsc_child_set_stream_methods(stream, child->stdin_stream);
        stdin_value = child->stdin_stream->event.value;
    } else {
        stdin_value = tsc_value_null();
    }
    tsc_object_set(object, tsc_str_from_lit("stdin", 5), stdin_value);
    if (pipe_stdout) {
        tsc_object_t* stream = tsc_object_new();
        child->stdout_stream->event.object = stream;
        child->stdout_stream->event.value = tsc_value_object(stream);
        tsc_child_set_stream_methods(stream, child->stdout_stream);
        stdout_value = child->stdout_stream->event.value;
    } else {
        stdout_value = tsc_value_null();
    }
    tsc_object_set(object, tsc_str_from_lit("stdout", 6), stdout_value);
    if (pipe_stderr) {
        tsc_object_t* stream = tsc_object_new();
        child->stderr_stream->event.object = stream;
        child->stderr_stream->event.value = tsc_value_object(stream);
        tsc_child_set_stream_methods(stream, child->stderr_stream);
        stderr_value = child->stderr_stream->event.value;
    } else {
        stderr_value = tsc_value_null();
    }
    tsc_object_set(object, tsc_str_from_lit("stderr", 6), stderr_value);
    tsc_array_t* stdio = tsc_array_new(sizeof(tsc_value_t), 3);
    tsc_array_push_value(stdio, stdin_value);
    tsc_array_push_value(stdio, stdout_value);
    tsc_array_push_value(stdio, stderr_value);
    tsc_object_set(object, tsc_str_from_lit("stdio", 5), tsc_value_array(stdio));
    if (!tsc_value_is_nullish(abort_signal)) {
        tsc_abort_signal_add_callback(abort_signal, tsc_child_process_abort, child);
    }
    child->poll_timer = tsc_set_interval(tsc_child_process_poll, child, 1.0);
    if (!isnan(timeout_ms) && !isinf(timeout_ms) && timeout_ms > 0.0) {
        child->timeout_timer = tsc_set_timeout(tsc_child_process_timeout, child, timeout_ms);
    }
    return child->event.value;
}

tsc_value_t tsc_child_process_exec_utf8(const tsc_str_t* command, const tsc_str_t* cwd, const tsc_array_t* env, const tsc_str_t* shell, double uid, double gid, double max_buffer, double timeout_ms, int timeout_signal) {
    tsc_array_t* args = tsc_array_new(sizeof(tsc_str_t*), 2);
    tsc_str_t* flag = tsc_str_from_lit("-c", 2);
    tsc_str_t* cmd = (tsc_str_t*)command;
    tsc_array_push_raw(args, &flag);
    tsc_array_push_raw(args, &cmd);
    return tsc_child_process_spawn_sync(shell ? shell : tsc_str_from_lit("/bin/sh", 7), args, cwd, NULL, env, NULL, NULL, true, false, true, true, false, false, false, uid, gid, max_buffer, timeout_ms, timeout_signal, true);
}

/* Actual crypto inputs retain their owners until all observable option reads
 * finish. A byte witness is refreshed at the native call boundary. */
typedef struct {tsc_value_t value;void* volatile root;tsc_buffer_t* volatile text;} crypto_input_t;
static crypto_input_t crypto_export_input(tsc_value_t value,bool text) {
    crypto_input_t input={value,tsc_value_gc_root(value),NULL};
    if(text&&crypto_is_string(value)) {
        input.text=tsc_buffer_from_str(tsc_str_to_well_formed(tsc_value_as_string(value)),NULL);
        return input;
    }
    tsc_byte_source_t witness=tsc_value_byte_source(value,true);
    if(!witness.valid)tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Crypto data must be a String or byte owner"));
    return input;
}
static tsc_buffer_t* crypto_export_bytes(crypto_input_t input) {
    if(input.text)return input.text;
    tsc_byte_source_t witness=tsc_value_byte_source(input.value,true);
    if(!witness.valid)tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Crypto byte owner is detached or outside its backing buffer"));
    tsc_buffer_t* buffer=TSC_GC_MALLOC(sizeof(*buffer));memset(buffer,0,sizeof(*buffer));
    buffer->data=witness.data;buffer->len=witness.length;buffer->data_owner=witness.backing?witness.backing->data:witness.data;
    return buffer;
}
static double crypto_export_integer(tsc_value_t value,double minimum,double maximum,const char* label) {
    double number=crypto_export_number(value);
    if(!isfinite(number)||floor(number)!=number||number<minimum||number>maximum)
        tsc_throw_error(TSC_ERROR_RANGE,crypto_key(label));
    return number;
}
static size_t crypto_export_extent(tsc_value_t value,size_t width,size_t maximum,const char* label) {
    double number=crypto_export_number(value)*(double)width;
    if(!isfinite(number)||number<0||number>(double)maximum)
        tsc_throw_error(TSC_ERROR_RANGE,crypto_key(label));
    return (size_t)number;
}
static const size_t crypto_element_widths[]={
#define TSC_TYPED_ARRAY(name,width,format) width,
#include "tsc_typed_array.def"
#undef TSC_TYPED_ARRAY
};
static size_t crypto_export_element_width(tsc_value_t value) {
    if(value_is_object_value(value)){
        tsc_object_t* object=value_ptr(value);
        if(object->is_typed_array&&!object->is_buffer)
            return crypto_element_widths[((tsc_typed_array_t*)object->class_ptr)->kind];
    }
    return 1;
}
static tsc_value_t crypto_export_box_string(const void* value){return tsc_value_string(*(tsc_str_t* const*)value);}
static bool crypto_export_unbox_string(tsc_value_t value,void* output){
    if(!crypto_is_string(value))return false;*(tsc_str_t**)output=tsc_value_as_string(value);return true;
}
static void crypto_export_scrypt_options(tsc_value_t options,double* values) {
    static const struct {const char* primary;const char* alias;double initial;} pairs[]={
        {"N","cost",16384},{"r","blockSize",8},{"p","parallelization",1},
    };
    for(size_t index=0;index<sizeof(pairs)/sizeof(*pairs);++index){
        values[index]=pairs[index].initial;
        if(!tsc_value_is_truthy(options))continue;
        bool primary=!tsc_value_is_undefined(tsc_value_get_prop(options,crypto_key(pairs[index].primary)));
        if(primary)values[index]=crypto_export_integer(tsc_value_get_prop(options,crypto_key(pairs[index].primary)),0,UINT32_MAX,"crypto.scryptSync option must be an unsigned integer");
        if(!tsc_value_is_undefined(tsc_value_get_prop(options,crypto_key(pairs[index].alias)))){
            if(primary)crypto_digest_error("Scrypt option aliases cannot both be present","ERR_INCOMPATIBLE_OPTION_PAIR");
            values[index]=crypto_export_integer(tsc_value_get_prop(options,crypto_key(pairs[index].alias)),0,UINT32_MAX,"crypto.scryptSync option must be an unsigned integer");
        }
        if(values[index]==0)values[index]=pairs[index].initial;
    }
    values[3]=33554432;
    if(tsc_value_is_truthy(options)&&!tsc_value_is_undefined(tsc_value_get_prop(options,crypto_key("maxmem")))){
        values[3]=crypto_export_integer(tsc_value_get_prop(options,crypto_key("maxmem")),0,9007199254740991.0,"crypto.scryptSync maxmem must be a non-negative integer");
        if(values[3]==0)values[3]=33554432;
    }
}
static tsc_value_t crypto_export_apply(void* environment,tsc_value_t receiver,tsc_array_t* args) {
    (void)receiver;const crypto_export_descriptor_t* entry=environment;
    switch(entry->operation){
        case CRYPTO_EXPORT_HASHES:{
            tsc_array_t* volatile names=tsc_crypto_get_hashes();
            return tsc_value_array(tsc_array_set_value_codec(names,crypto_export_box_string,crypto_export_unbox_string));
        }
        case CRYPTO_EXPORT_RANDOM_BYTES:{
            double requested=crypto_export_number(crypto_argument(args,0));
            if(!(requested>=0&&requested<=2147483647.0))crypto_range_error("size",">= 0 && <= 2147483647",requested);
            size_t length=(size_t)requested;
            /* The existing native profile is synchronous; callback overloads
             * require the queued host operation rather than ignored execution. */
            if(!tsc_value_is_undefined(crypto_argument(args,1)))
                tsc_throw_error(TSC_ERROR_TYPE,crypto_key("crypto.randomBytes callback requires an asynchronous host operation"));
            return tsc_value_buffer(tsc_crypto_random_bytes((double)length));
        }
        case CRYPTO_EXPORT_RANDOM_FILL:{
            tsc_value_t value=crypto_argument(args,0);crypto_input_t input=crypto_export_input(value,false);
            tsc_buffer_t* volatile bytes=crypto_export_bytes(input);size_t width=crypto_export_element_width(value);
            tsc_value_t offset_value=crypto_argument(args,1),size_value=crypto_argument(args,2);
            size_t offset=tsc_value_is_undefined(offset_value)?0:crypto_export_extent(offset_value,width,bytes->len<INT_MAX?bytes->len:INT_MAX,"crypto.randomFillSync offset is outside its byte range");
            size_t length=tsc_value_is_undefined(size_value)?bytes->len-offset:crypto_export_extent(size_value,width,INT_MAX,"crypto.randomFillSync size is outside its byte range");
            if(length>INT_MAX||length>bytes->len-offset)tsc_throw_error(TSC_ERROR_RANGE,crypto_key("crypto.randomFillSync size is outside the buffer bounds"));
            (void)tsc_crypto_random_fill_sync(bytes,(double)offset,(double)length,false,false);return value;
        }
        case CRYPTO_EXPORT_RANDOM_UUID:{
            tsc_value_t options=crypto_argument(args,0);
            if(!tsc_value_is_undefined(options)){
                if(!tsc_value_is_object(options)||tsc_value_is_callable(options))
                    tsc_throw_error(TSC_ERROR_TYPE,crypto_key("crypto.randomUUID options must be an object"));
                tsc_value_t cache=tsc_value_get_prop(options,crypto_key("disableEntropyCache"));
                if(!tsc_value_is_undefined(cache)&&!(value_is_box(cache)&&(value_tag(cache)==TSC_VALUE_TAG_TRUE||value_tag(cache)==TSC_VALUE_TAG_FALSE)))
                    tsc_throw_error(TSC_ERROR_TYPE,crypto_key("crypto.randomUUID disableEntropyCache must be a Boolean"));
            }
            return tsc_value_string(tsc_crypto_random_uuid());
        }
        case CRYPTO_EXPORT_TIMING_EQUAL:{
            crypto_input_t left=crypto_export_input(crypto_argument(args,0),false),right=crypto_export_input(crypto_argument(args,1),false);
            tsc_buffer_t* volatile a=crypto_export_bytes(left);tsc_buffer_t* volatile b=crypto_export_bytes(right);
            return tsc_value_bool(tsc_crypto_timing_safe_equal(a,b));
        }
        case CRYPTO_EXPORT_PBKDF2:{
            tsc_value_t digest=crypto_argument(args,4);
            if(!crypto_is_string(digest))tsc_throw_error(TSC_ERROR_TYPE,crypto_key("crypto.pbkdf2Sync digest must be a String"));
            tsc_str_t* volatile algorithm=tsc_value_as_string(digest);
            crypto_input_t password=crypto_export_input(crypto_argument(args,0),true),salt=crypto_export_input(crypto_argument(args,1),true);
            double iterations=crypto_export_number(crypto_argument(args,2));
            crypto_int32(iterations,"iterations",1,">= 1 && <= 2147483647");
            double length=crypto_export_number(crypto_argument(args,3));
            crypto_int32(length,"keylen",0,">= 0 && <= 2147483647");
            tsc_buffer_t* volatile p=crypto_export_bytes(password);tsc_buffer_t* volatile s=crypto_export_bytes(salt);
            if(p->len>INT_MAX||s->len>INT_MAX)tsc_throw_error(TSC_ERROR_RANGE,crypto_key("crypto.pbkdf2Sync input is too large"));
            return tsc_value_buffer(crypto_pbkdf2_bytes(p->data,p->len,s->data,s->len,iterations,length,algorithm));
        }
        case CRYPTO_EXPORT_SCRYPT:{
            crypto_input_t password=crypto_export_input(crypto_argument(args,0),true),salt=crypto_export_input(crypto_argument(args,1),true);
            double length=crypto_export_number(crypto_argument(args,2));
            crypto_int32(length,"keylen",0,">= 0 && <= 2147483647");
            double options[4];crypto_export_scrypt_options(crypto_argument(args,3),options);
            tsc_buffer_t* volatile p=crypto_export_bytes(password);tsc_buffer_t* volatile s=crypto_export_bytes(salt);
            return tsc_value_buffer(crypto_scrypt_bytes(p->data,p->len,s->data,s->len,length,options[0],options[1],options[2],options[3]));
        }
        default:tsc_throw_error(TSC_ERROR_TYPE,crypto_key("Crypto export operation cannot be represented"));
    }
    return tsc_value_undefined();
}

/* Ordinary child-process export owners. The synchronous callback profile is
 * intentionally retained; invocation and role selection use actual values. */
typedef enum {
#define TSC_CHILD_PROCESS_OPERATION(name, operation, shape, result, arity) CHILD_##operation,
#include "tsc_child_process_operations.def"
#undef TSC_CHILD_PROCESS_OPERATION
} child_operation_t;
typedef struct { const char* name; child_operation_t operation; bool file_arguments; int arity; } child_operation_descriptor_t;
#define CHILD_SHAPE_COMMAND false
#define CHILD_SHAPE_FILE_ARGUMENTS true
static const child_operation_descriptor_t child_operations[] = {
#define TSC_CHILD_PROCESS_OPERATION(name, operation, shape, result, arity) {#name, CHILD_##operation, CHILD_SHAPE_##shape, arity},
#include "tsc_child_process_operations.def"
#undef TSC_CHILD_PROCESS_OPERATION
};
static tsc_value_t child_actual(tsc_array_t* args, size_t position) {
    return args && position < (size_t)tsc_array_length(args)
        ? tsc_value_get_index(tsc_value_array(args), (double)position) : tsc_value_undefined();
}
static bool child_type(tsc_value_t value, const char* name) {
    return tsc_str_eq(tsc_value_typeof(value), tsc_str_from_cstr(name));
}
static void child_invalid(void) {
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("unsupported child_process argument or option value"));
}
static tsc_str_t* child_string(tsc_value_t value) {
    if (!child_type(value, "string")) child_invalid();
    return tsc_value_as_string(value);
}
static tsc_str_t* child_optional_string(tsc_value_t value) {
    return tsc_value_is_nullish(value) ? NULL : child_string(value);
}
static double child_number(tsc_value_t value) {
    if (tsc_value_is_undefined(value)) return -1.0;
    if (!child_type(value, "number")) child_invalid();
    return tsc_value_as_num(value);
}
static int child_signal(tsc_value_t value) {
    if (tsc_value_is_undefined(value)) return 15;
    if (child_type(value,"number")) {
        double number=tsc_value_as_num(value);
        if (number >= 1 && number <= 15 && number == floor(number)) return (int)number;
    } else if (child_type(value,"string")) {
        int number=tsc_posix_signal_number(tsc_value_as_string(value));
        if (number >= 1 && number <= 15) return number;
    }
    child_invalid(); return 15;
}
static tsc_array_t* child_arguments(tsc_value_t value) {
    if (!tsc_value_is_array(value)) child_invalid();
    tsc_array_t* volatile out=tsc_array_new(sizeof(tsc_str_t*),0);
    double length=tsc_array_length(tsc_value_as_array(value));
    for (double index=0;index<length;++index) {
        tsc_str_t* item=tsc_value_to_string(tsc_value_get_index(value,index));
        if (!tsc_os_text_valid(item)) {
            char subject[64];snprintf(subject,sizeof subject,"argument 'args[%.0f]'",index);
            tsc_throw_value(tsc_os_nul_error(item,subject,TSC_OS_TEXT_STRING));
        }
        tsc_array_push_raw(out,&item);
    }
    return out;
}
static tsc_array_t* child_environment(tsc_value_t value) {
    if (tsc_value_is_nullish(value)) return NULL;
    if (!tsc_value_is_object(value)) child_invalid();
    tsc_array_t* volatile out=tsc_array_new(sizeof(tsc_str_t*),0);
    tsc_array_t* volatile keys=tsc_value_own_keys(value);
    for (double index=0;index<tsc_array_length(keys);++index) {
        tsc_str_t* volatile name=TSC_ARR(tsc_str_t*,keys,(size_t)index);
        if (!tsc_value_property_is_enumerable(value,name)) continue;
        tsc_value_t item=tsc_value_get_prop(value,name);
        if (tsc_value_is_undefined(item)) continue;
        tsc_str_t* text=tsc_value_to_string(item);
        if (!tsc_os_text_valid(name) || !tsc_os_text_valid(text)) {
            tsc_str_t* subject=tsc_str_concat_n(3,tsc_str_from_lit("property 'options.env['",23),name,tsc_str_from_lit("']'",3));
            tsc_throw_value(tsc_os_nul_error_subject(tsc_os_text_valid(name)?text:name,subject,TSC_OS_TEXT_STRING));
        }
        tsc_str_t* pair=tsc_str_concat_n(3,name,tsc_str_from_lit("=",1),text);
        tsc_array_push_raw(out,&pair);
    }
    return out;
}
typedef enum {CHILD_PIPE, CHILD_IGNORE, CHILD_INHERIT} child_stdio_t;
static child_stdio_t child_stdio_mode(tsc_value_t value, int fd) {
    if (tsc_value_is_nullish(value)) return CHILD_PIPE;
    if (child_type(value,"number") && tsc_value_as_num(value)==fd) return CHILD_INHERIT;
    if (child_type(value,"string")) {
        tsc_str_t* text=tsc_value_as_string(value);
        if (tsc_str_eq(text,tsc_str_from_lit("pipe",4))) return CHILD_PIPE;
        if (tsc_str_eq(text,tsc_str_from_lit("ignore",6))) return CHILD_IGNORE;
        if (tsc_str_eq(text,tsc_str_from_lit("inherit",7))) return CHILD_INHERIT;
    }
    child_invalid(); return CHILD_PIPE;
}
typedef enum {CHILD_CWD, CHILD_INPUT, CHILD_ENV, CHILD_SHELL, CHILD_ARGV0,
    CHILD_UID, CHILD_GID, CHILD_MAX_BUFFER, CHILD_TIMEOUT, CHILD_KILL_SIGNAL,
    CHILD_ENCODING, CHILD_STDIO, CHILD_DETACHED, CHILD_SIGNAL, CHILD_OPTION_COUNT} child_option_t;
static const char* child_option_names[CHILD_OPTION_COUNT]={"cwd","input","env","shell","argv0",
    "uid","gid","maxBuffer","timeout","killSignal","encoding","stdio","detached","signal"};
static tsc_value_t child_operation_apply(void* environment, tsc_value_t receiver, tsc_array_t* actuals) {
    (void)receiver;
    const child_operation_descriptor_t* descriptor=environment;
    if (descriptor->operation==CHILD_FORK) {
        tsc_throw_error(TSC_ERROR_TYPE,tsc_str_from_cstr("child_process.fork requires an AOT child-module and IPC owner"));
    }
    tsc_str_t* volatile file=child_string(child_actual(actuals,0));
    tsc_os_text_check(file,descriptor->file_arguments?"argument 'file'":"argument 'command'",TSC_OS_TEXT_STRING);
    size_t cursor=1;
    tsc_array_t* volatile arguments=NULL;
    if (descriptor->file_arguments && tsc_value_is_array(child_actual(actuals,cursor))) {
        arguments=child_arguments(child_actual(actuals,cursor++));
    }
    bool callback_operation=descriptor->operation==CHILD_EXEC || descriptor->operation==CHILD_EXEC_FILE;
    tsc_value_t options=child_actual(actuals,cursor),callback=tsc_value_undefined();
    void* volatile options_root=tsc_value_gc_root(options);
    if (callback_operation && tsc_value_is_callable(options)) {callback=options;options=tsc_value_undefined();}
    else {++cursor;if (callback_operation) callback=child_actual(actuals,cursor);}
    void* volatile callback_root=tsc_value_gc_root(callback);
    if (!tsc_value_is_nullish(options) && !tsc_value_is_object(options)) child_invalid();
    if (callback_operation && !tsc_value_is_undefined(callback) && !tsc_value_is_callable(callback)) child_invalid();
    /* One presence-bearing option collection preserves each actual Get once.
     * Companion pointer roots retain boxed owners across later getters. */
    tsc_value_t slots[CHILD_OPTION_COUNT]; void* volatile roots[CHILD_OPTION_COUNT];
    for (size_t index=0;index<CHILD_OPTION_COUNT;++index) {
        slots[index]=tsc_value_is_nullish(options)?tsc_value_undefined():tsc_value_get_prop(options,tsc_str_from_cstr(child_option_names[index]));
        roots[index]=tsc_value_gc_root(slots[index]);
    }
    tsc_str_t* volatile cwd=child_optional_string(slots[CHILD_CWD]);
    tsc_os_text_check(cwd,"property 'options.cwd'",TSC_OS_TEXT_PATH);
    tsc_str_t* volatile input=child_optional_string(slots[CHILD_INPUT]);
    tsc_str_t* volatile shell=NULL;
    if (!tsc_value_is_undefined(slots[CHILD_SHELL])) {
        if (child_type(slots[CHILD_SHELL],"boolean")) {if(tsc_value_as_bool(slots[CHILD_SHELL]))shell=tsc_str_from_lit("/bin/sh",7);}
        else shell=child_string(slots[CHILD_SHELL]);
    }
    tsc_os_text_check(shell,"property 'options.shell'",TSC_OS_TEXT_STRING);
    tsc_str_t* volatile argv0=child_optional_string(slots[CHILD_ARGV0]);
    tsc_os_text_check(argv0,"property 'options.argv0'",TSC_OS_TEXT_STRING);
    /* Node validates the environment after the scalar spawn options. */
    tsc_array_t* volatile env=child_environment(slots[CHILD_ENV]);
    double uid=child_number(slots[CHILD_UID]),gid=child_number(slots[CHILD_GID]);
    double max_buffer=child_number(slots[CHILD_MAX_BUFFER]),timeout=child_number(slots[CHILD_TIMEOUT]);
    int signal=child_signal(slots[CHILD_KILL_SIGNAL]);
    bool utf8=callback_operation;
    if (!tsc_value_is_undefined(slots[CHILD_ENCODING]) && !tsc_value_is_nullish(slots[CHILD_ENCODING])) {
        tsc_str_t* encoding=child_string(slots[CHILD_ENCODING]);
        if (tsc_str_eq(encoding,tsc_str_from_lit("utf8",4)) || tsc_str_eq(encoding,tsc_str_from_lit("utf-8",5)))utf8=true;
        else if(tsc_str_eq(encoding,tsc_str_from_lit("buffer",6)))utf8=false;
        else child_invalid();
    }
    bool detached=tsc_value_is_truthy(slots[CHILD_DETACHED]);
    child_stdio_t stdio[3]={CHILD_PIPE,CHILD_PIPE,CHILD_PIPE};
    if (!tsc_value_is_undefined(slots[CHILD_STDIO])) {
        bool list=tsc_value_is_array(slots[CHILD_STDIO]);
        for (int fd=0;fd<3;++fd)stdio[fd]=child_stdio_mode(list?tsc_value_get_index(slots[CHILD_STDIO],fd):slots[CHILD_STDIO],fd);
    }
    if (descriptor->operation==CHILD_EXEC_SYNC || descriptor->operation==CHILD_EXEC_FILE_SYNC) {
        tsc_buffer_t* volatile bytes=descriptor->operation==CHILD_EXEC_SYNC
            ? tsc_child_process_exec_sync(file,cwd,input,env,shell,uid,gid,max_buffer,timeout,signal)
            : tsc_child_process_exec_file_sync(file,arguments,cwd,input,env,shell,argv0,uid,gid,max_buffer,timeout,signal);
        return utf8?tsc_value_string(tsc_buffer_to_string(bytes,tsc_str_from_lit("utf8",4))):tsc_value_buffer(bytes);
    }
    if (descriptor->operation==CHILD_SPAWN) return tsc_child_process_spawn(file,arguments,cwd,env,shell,argv0,
        stdio[0]==CHILD_PIPE,stdio[0]==CHILD_IGNORE,stdio[1]==CHILD_PIPE,stdio[1]==CHILD_IGNORE,stdio[1]==CHILD_INHERIT,
        stdio[2]==CHILD_PIPE,stdio[2]==CHILD_IGNORE,stdio[2]==CHILD_INHERIT,detached,uid,gid,timeout,signal,slots[CHILD_SIGNAL]);
    tsc_value_t result=descriptor->operation==CHILD_EXEC
        ? tsc_child_process_exec_utf8(file,cwd,env,shell,uid,gid,max_buffer,timeout,signal)
        : tsc_child_process_spawn_sync(file,arguments,cwd,callback_operation?NULL:input,env,shell,argv0,
            callback_operation||stdio[0]==CHILD_PIPE,!callback_operation&&stdio[0]==CHILD_IGNORE,
            callback_operation||stdio[1]==CHILD_PIPE,callback_operation||stdio[2]==CHILD_PIPE,
            !callback_operation&&stdio[1]==CHILD_INHERIT,!callback_operation&&stdio[2]==CHILD_INHERIT,
            !callback_operation&&detached,uid,gid,max_buffer,timeout,signal,utf8);
    void* volatile result_root=tsc_value_gc_root(result);
    if (callback_operation && tsc_value_is_callable(callback)) {
        tsc_value_t error=tsc_value_get_prop(result,tsc_str_from_lit("error",5));
        if (tsc_value_is_undefined(error))error=tsc_value_as_num(tsc_value_get_prop(result,tsc_str_from_lit("status",6)))==0
            ?tsc_value_null():tsc_value_string(tsc_str_from_cstr("child_process command failed"));
        tsc_array_t* volatile values=tsc_array_new(sizeof(tsc_value_t),0);
        tsc_array_push_raw(values,&error);
        tsc_value_t stdout=tsc_value_get_prop(result,tsc_str_from_lit("stdout",6));tsc_array_push_raw(values,&stdout);
        tsc_value_t stderr=tsc_value_get_prop(result,tsc_str_from_lit("stderr",6));tsc_array_push_raw(values,&stderr);
        (void)tsc_value_apply_function(callback,tsc_value_undefined(),tsc_value_array(values));
    }
    (void)roots;(void)options_root;(void)callback_root;(void)result_root;
    return callback_operation?tsc_value_undefined():result;
}
typedef struct {tsc_object_t* ordinary;tsc_object_t* namespace_object;tsc_value_t* functions;void** roots;} child_module_state_t;
static const char child_module_key;
static child_module_state_t* child_module_state(void) {
    child_module_state_t* state=tsc_realm_state_get(&child_module_key);
    if (!state) {state=TSC_GC_MALLOC(sizeof(*state));memset(state,0,sizeof(*state));tsc_realm_state_set(&child_module_key,state);}
    return state;
}
static tsc_value_t child_export_owner(size_t index) {
    child_module_state_t* volatile state=child_module_state();
    if (!state->functions) {
        state->functions=TSC_GC_MALLOC(sizeof(child_operations)/sizeof(*child_operations)*sizeof(*state->functions));
        state->roots=TSC_GC_MALLOC(sizeof(child_operations)/sizeof(*child_operations)*sizeof(*state->roots));
        memset(state->roots,0,sizeof(child_operations)/sizeof(*child_operations)*sizeof(*state->roots));
    }
    if (!state->roots[index]) {
        state->functions[index]=tsc_value_function_generic_named(child_operation_apply,(void*)&child_operations[index],
            child_operations[index].arity,tsc_str_from_cstr(child_operations[index].name));
        state->roots[index]=tsc_value_gc_root(state->functions[index]);
    }
    return state->functions[index];
}
static tsc_value_t child_module_default(void* environment,tsc_value_t receiver) {
    (void)environment;(void)receiver;return tsc_child_process_module_value(false);
}
#define TSC_CHILD_PROCESS_OPERATION(name, operation, shape, result, arity) \
static tsc_value_t child_export_##name(void* environment,tsc_value_t receiver) { \
    (void)environment;(void)receiver;return child_export_owner(CHILD_##operation); \
}
#include "tsc_child_process_operations.def"
#undef TSC_CHILD_PROCESS_OPERATION
static const tsc_accessor_getter_t child_export_getters[]={
#define TSC_CHILD_PROCESS_OPERATION(name, operation, shape, result, arity) child_export_##name,
#include "tsc_child_process_operations.def"
#undef TSC_CHILD_PROCESS_OPERATION
};
tsc_value_t tsc_child_process_module_value(bool namespace_object) {
    child_module_state_t* volatile state=child_module_state();
    if (!state->ordinary) {
        state->ordinary=tsc_object_new();state->namespace_object=tsc_module_namespace_new();
        for(size_t index=0;index<sizeof(child_operations)/sizeof(*child_operations);++index) {
            tsc_str_t* name=tsc_str_from_cstr(child_operations[index].name);
            tsc_value_t value=child_export_owner(index);
            tsc_object_define(state->ordinary,name,value,true,true,true);
            (void)tsc_module_namespace_define(state->namespace_object,name,child_export_getters[index]);
        }
        (void)tsc_module_namespace_define(state->namespace_object,tsc_str_from_lit("default",7),child_module_default);
        tsc_module_namespace_finalize(state->namespace_object);
    }
    return tsc_value_object(namespace_object?state->namespace_object:state->ordinary);
}
tsc_value_t tsc_child_process_export_value(tsc_str_t* name) {
    return tsc_value_get_prop(tsc_child_process_module_value(true),name);
}

/* ---------------- URL ---------------- */

tsc_str_t* str_from_range(const char* data, size_t start, size_t end) {
    if (end < start) end = start;
    tsc_str_t* out = str_alloc(end - start);
    if (end > start) memcpy((char*)out->data, data + start, end - start);
    return out;
}

size_t find_byte(const char* data, size_t start, size_t end, char needle) {
    for (size_t i = start; i < end; i++) {
        if (data[i] == needle) return i;
    }
    return (size_t)-1;
}

size_t first_of_url_tail(const char* data, size_t start, size_t end) {
    for (size_t i = start; i < end; i++) {
        if (data[i] == '/' || data[i] == '?' || data[i] == '#') return i;
    }
    return end;
}

bool tsc_url_can_parse(const tsc_str_t* input) {
    const char* d = input->data;
    size_t n = input->len;
    size_t scheme_colon = find_byte(d, 0, n, ':');
    return scheme_colon != (size_t)-1 &&
        scheme_colon + 2 < n &&
        d[scheme_colon + 1] == '/' &&
        d[scheme_colon + 2] == '/';
}

tsc_str_t* tsc_url_resolve_base(const tsc_str_t* input, const tsc_str_t* base) {
    if (tsc_url_can_parse(input)) return (tsc_str_t*)input;
    if (!base || !tsc_url_can_parse(base)) return NULL;

    tsc_url_t* b = tsc_url_new(base);
    /* Relative references retain the full authority, including user info;
     * origin intentionally excludes those credentials. */
    size_t authority_start = find_byte(base->data, 0, base->len, ':') + 3;
    tsc_str_t* authority = str_from_range(base->data, 0,
        first_of_url_tail(base->data, authority_start, base->len));
    if (input->len >= 2 && input->data[0] == '/' && input->data[1] == '/') {
        return tsc_str_concat(b->protocol, input);
    }
    if (input->len > 0 && input->data[0] == '/') {
        return tsc_str_concat(authority, input);
    }
    if (input->len > 0 && input->data[0] == '?') {
        return tsc_str_concat(tsc_str_concat(authority, b->pathname), input);
    }
    if (input->len > 0 && input->data[0] == '#') {
        return tsc_str_concat(tsc_str_concat(tsc_str_concat(authority, b->pathname), b->search), input);
    }

    size_t slash = b->pathname->len;
    while (slash > 0 && b->pathname->data[slash - 1] != '/') slash--;
    tsc_str_t* dir = str_from_range(b->pathname->data, 0, slash);
    tsc_str_t* path = tsc_str_concat(dir, input);
    if (path->len == 0 || path->data[0] != '/') {
        path = tsc_str_concat(tsc_str_from_lit("/", 1), path);
    }
    return tsc_str_concat(authority, path);
}

bool tsc_url_can_parse_base(const tsc_str_t* input, const tsc_str_t* base) {
    tsc_str_t* resolved = tsc_url_resolve_base(input, base);
    return resolved && tsc_url_can_parse(resolved);
}

int url_hex_value(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

tsc_str_t* url_percent_decode_path(const tsc_str_t* path) {
    size_t out_len = 0;
    for (size_t i = 0; i < path->len; i++) {
        if (path->data[i] == '%') {
            if (i + 2 >= path->len || url_hex_value(path->data[i + 1]) < 0 || url_hex_value(path->data[i + 2]) < 0) {
                tsc_throw_str(tsc_str_from_cstr("URL: invalid percent escape in file URL path"));
            }
            i += 2;
        }
        out_len++;
    }
    tsc_str_t* out = str_alloc(out_len);
    char* dst = (char*)out->data;
    size_t pos = 0;
    for (size_t i = 0; i < path->len; i++) {
        if (path->data[i] == '%') {
            int hi = url_hex_value(path->data[i + 1]);
            int lo = url_hex_value(path->data[i + 2]);
            dst[pos++] = (char)((hi << 4) | lo);
            i += 2;
        } else {
            dst[pos++] = path->data[i];
        }
    }
    return out;
}

bool url_path_encode_byte(unsigned char ch) {
    return ch <= 0x20 || ch >= 0x7f || ch == '%' || ch == '#' || ch == '?';
}

tsc_str_t* url_percent_encode_path(const tsc_str_t* path) {
    static const char hex[] = "0123456789ABCDEF";
    size_t out_len = 0;
    for (size_t i = 0; i < path->len; i++) {
        unsigned char ch = (unsigned char)path->data[i];
        out_len += url_path_encode_byte(ch) ? 3 : 1;
    }
    tsc_str_t* out = str_alloc(out_len);
    char* dst = (char*)out->data;
    size_t pos = 0;
    for (size_t i = 0; i < path->len; i++) {
        unsigned char ch = (unsigned char)path->data[i];
        if (url_path_encode_byte(ch)) {
            dst[pos++] = '%';
            dst[pos++] = hex[ch >> 4];
            dst[pos++] = hex[ch & 15];
        } else {
            dst[pos++] = (char)ch;
        }
    }
    return out;
}

tsc_url_t* tsc_url_new(const tsc_str_t* input) {
    const char* d = input->data;
    size_t n = input->len;
    tsc_url_t* u = (tsc_url_t*)TSC_GC_MALLOC(sizeof(tsc_url_t));
    u->object = NULL;
    u->search_params = NULL;
    u->username = tsc_str_from_lit("", 0);
    u->password = tsc_str_from_lit("", 0);
    u->href = (tsc_str_t*)input;
    u->protocol = tsc_str_from_lit("", 0);
    u->host = tsc_str_from_lit("", 0);
    u->hostname = tsc_str_from_lit("", 0);
    u->port = tsc_str_from_lit("", 0);
    u->pathname = tsc_str_from_lit("/", 1);
    u->search = tsc_str_from_lit("", 0);
    u->hash = tsc_str_from_lit("", 0);
    u->origin = tsc_str_from_lit("", 0);

    size_t scheme_colon = find_byte(d, 0, n, ':');
    if (!tsc_url_can_parse(input)) {
        tsc_throw_str(tsc_str_from_cstr("URL: only absolute URLs with // authority are supported"));
    }
    u->protocol = str_from_range(d, 0, scheme_colon + 1);

    size_t authority_start = scheme_colon + 3;
    size_t authority_end = first_of_url_tail(d, authority_start, n);
    size_t user_end = find_byte(d, authority_start, authority_end, '@');
    if (user_end != (size_t)-1) {
        size_t password_start = find_byte(d, authority_start, user_end, ':');
        u->username = str_from_range(d, authority_start, password_start == (size_t)-1 ? user_end : password_start);
        if (password_start != (size_t)-1) u->password = str_from_range(d, password_start + 1, user_end);
        authority_start = user_end + 1;
    }
    u->host = str_from_range(d, authority_start, authority_end);

    size_t port_colon = find_byte(d, authority_start, authority_end, ':');
    if (port_colon == (size_t)-1) {
        u->hostname = str_from_range(d, authority_start, authority_end);
    } else {
        u->hostname = str_from_range(d, authority_start, port_colon);
        u->port = str_from_range(d, port_colon + 1, authority_end);
    }

    size_t hash_pos = find_byte(d, authority_end, n, '#');
    size_t query_pos = find_byte(d, authority_end, hash_pos == (size_t)-1 ? n : hash_pos, '?');
    size_t path_end = n;
    if (query_pos != (size_t)-1) path_end = query_pos;
    if (hash_pos != (size_t)-1 && hash_pos < path_end) path_end = hash_pos;
    if (authority_end < n && d[authority_end] == '/') {
        u->pathname = str_from_range(d, authority_end, path_end);
    }
    if (query_pos != (size_t)-1) {
        size_t search_end = hash_pos != (size_t)-1 && hash_pos > query_pos ? hash_pos : n;
        u->search = str_from_range(d, query_pos, search_end);
    }
    if (hash_pos != (size_t)-1) {
        u->hash = str_from_range(d, hash_pos, n);
    }
    tsc_str_t* slash = tsc_str_from_lit("//", 2);
    u->origin = tsc_str_concat(tsc_str_concat(u->protocol, slash), u->host);
    return u;
}

tsc_url_t* tsc_url_new_base(const tsc_str_t* input, const tsc_str_t* base) {
    tsc_str_t* resolved = tsc_url_resolve_base(input, base);
    if (!resolved) {
        tsc_throw_str(tsc_str_from_cstr("URL: base URL must be absolute when resolving relative input"));
    }
    return tsc_url_new(resolved);
}

tsc_str_t* tsc_url_file_path(const tsc_url_t* url) {
    if (!url || !tsc_str_eq(url->protocol, tsc_str_from_lit("file:", 5))) {
        tsc_throw_str(tsc_str_from_cstr("URL: filesystem paths only support file: URLs"));
    }
    if (url->host->len != 0 && !tsc_str_eq(url->host, tsc_str_from_lit("localhost", 9))) {
        tsc_throw_str(tsc_str_from_cstr("URL: filesystem file: URLs must not have a remote host"));
    }
    return url_percent_decode_path(url->pathname);
}

tsc_str_t* tsc_url_file_url_to_path(const tsc_str_t* input) {
    return tsc_url_file_path(tsc_url_new(input));
}

tsc_url_t* tsc_url_path_to_file_url(const tsc_str_t* path) {
    tsc_str_t* absolute = tsc_path_is_absolute(path) ? (tsc_str_t*)path : tsc_path_resolve(1, path);
    absolute = tsc_path_normalize(absolute);
    if (!tsc_path_is_absolute(absolute)) {
        absolute = tsc_str_concat(tsc_str_from_lit("/", 1), absolute);
    }
    tsc_str_t* encoded = url_percent_encode_path(absolute);
    return tsc_url_new(tsc_str_concat(tsc_str_from_lit("file://", 7), encoded));
}

static tsc_str_t* url_query_decode_range(const char* data, size_t start, size_t end) {
    tsc_str_t* out = str_alloc(end - start);
    char* w = (char*)out->data;
    size_t j = 0;
    for (size_t i = start; i < end; i++) {
        if (data[i] == '+') {
            w[j++] = ' ';
        } else if (data[i] == '%' && i + 2 < end && url_hex_value(data[i + 1]) >= 0 && url_hex_value(data[i + 2]) >= 0) {
            int hi = url_hex_value(data[i + 1]);
            int lo = url_hex_value(data[i + 2]);
            w[j++] = (char)((hi << 4) | lo);
            i += 2;
        } else {
            w[j++] = data[i];
        }
    }
    out->len = j;
    ((char*)out->data)[j] = '\0';
    return out;
}

static bool url_query_encode_byte(unsigned char ch) {
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) return false;
    return !(ch == '*' || ch == '-' || ch == '.' || ch == '_');
}

static tsc_str_t* url_query_encode(const tsc_str_t* input) {
    size_t out_len = 0;
    for (size_t i = 0; i < input->len; i++) {
        unsigned char ch = (unsigned char)input->data[i];
        out_len += ch == ' ' ? 1 : (url_query_encode_byte(ch) ? 3 : 1);
    }
    tsc_str_t* out = str_alloc(out_len);
    char* w = (char*)out->data;
    size_t j = 0;
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < input->len; i++) {
        unsigned char ch = (unsigned char)input->data[i];
        if (ch == ' ') {
            w[j++] = '+';
        } else if (url_query_encode_byte(ch)) {
            w[j++] = '%';
            w[j++] = hex[ch >> 4];
            w[j++] = hex[ch & 15];
        } else {
            w[j++] = (char)ch;
        }
    }
    return out;
}

static void tsc_url_search_params_reserve(tsc_url_search_params_t* params, size_t need) {
    if (params->cap >= need) return;
    size_t next = params->cap ? params->cap * 2 : 4;
    while (next < need) next *= 2;
    params->items = (tsc_url_search_param_t*)TSC_GC_REALLOC(params->items, tsc_alloc_size((size_t)(next), sizeof(tsc_url_search_param_t)));
    params->cap = next;
}

void tsc_url_search_params_append(tsc_url_search_params_t* params, const tsc_str_t* name, const tsc_str_t* value) {
    tsc_url_search_params_reserve(params, params->len + 1);
    params->items[params->len].name = (tsc_str_t*)name;
    params->items[params->len].value = (tsc_str_t*)value;
    params->len++;
}

tsc_url_search_params_t* tsc_url_search_params_new(const tsc_str_t* init) {
    tsc_url_search_params_t* params = (tsc_url_search_params_t*)TSC_GC_MALLOC(sizeof(tsc_url_search_params_t));
    params->object = NULL;
    params->owner_url = NULL;
    params->items = NULL;
    params->len = 0;
    params->cap = 0;
    if (!init || init->len == 0) return params;
    const char* d = init->data;
    size_t n = init->len;
    size_t start = (n > 0 && d[0] == '?') ? 1 : 0;
    while (start <= n) {
        size_t amp = find_byte(d, start, n, '&');
        size_t end = amp == (size_t)-1 ? n : amp;
        if (end > start) {
            size_t eq = find_byte(d, start, end, '=');
            size_t name_end = eq == (size_t)-1 ? end : eq;
            size_t value_start = eq == (size_t)-1 ? end : eq + 1;
            tsc_url_search_params_append(
                params,
                url_query_decode_range(d, start, name_end),
                url_query_decode_range(d, value_start, end)
            );
        }
        if (amp == (size_t)-1) break;
        start = amp + 1;
    }
    return params;
}

void tsc_url_search_params_delete(tsc_url_search_params_t* params, const tsc_str_t* name, const tsc_str_t* value) {
    size_t w = 0;
    for (size_t i = 0; i < params->len; i++) {
        bool match = tsc_str_eq(params->items[i].name, name) && (!value || tsc_str_eq(params->items[i].value, value));
        if (!match) {
            params->items[w++] = params->items[i];
        }
    }
    params->len = w;
}

tsc_str_t* tsc_url_search_params_get(const tsc_url_search_params_t* params, const tsc_str_t* name) {
    for (size_t i = 0; i < params->len; i++) {
        if (tsc_str_eq(params->items[i].name, name)) return params->items[i].value;
    }
    return NULL;
}

tsc_array_t* tsc_url_search_params_get_all(const tsc_url_search_params_t* params, const tsc_str_t* name) {
    size_t count = 0;
    for (size_t i = 0; i < params->len; i++) {
        if (tsc_str_eq(params->items[i].name, name)) {
            count++;
        }
    }
    tsc_array_t* a = tsc_array_new(sizeof(tsc_str_t*), count ? count : 1);
    size_t w = 0;
    for (size_t i = 0; i < params->len; i++) {
        if (tsc_str_eq(params->items[i].name, name)) {
            ((tsc_str_t**)a->data)[w++] = params->items[i].value;
        }
    }
    a->len = count;
    return a;
}

bool tsc_url_search_params_has(const tsc_url_search_params_t* params, const tsc_str_t* name, const tsc_str_t* value) {
    for (size_t i = 0; i < params->len; i++) {
        if (tsc_str_eq(params->items[i].name, name) && (!value || tsc_str_eq(params->items[i].value, value))) {
            return true;
        }
    }
    return false;
}

void tsc_url_search_params_set(tsc_url_search_params_t* params, const tsc_str_t* name, const tsc_str_t* value) {
    bool found = false;
    size_t w = 0;
    for (size_t i = 0; i < params->len; i++) {
        if (tsc_str_eq(params->items[i].name, name)) {
            if (!found) {
                params->items[w].name = (tsc_str_t*)name;
                params->items[w].value = (tsc_str_t*)value;
                w++;
                found = true;
            }
        } else {
            params->items[w++] = params->items[i];
        }
    }
    params->len = w;
    if (!found) tsc_url_search_params_append(params, name, value);
}

tsc_str_t* tsc_url_search_params_to_string(const tsc_url_search_params_t* params) {
    if (!params || params->len == 0) return tsc_str_from_lit("", 0);
    tsc_str_t** names = (tsc_str_t**)TSC_GC_MALLOC(tsc_alloc_size((size_t)(params->len), sizeof(tsc_str_t*)));
    tsc_str_t** values = (tsc_str_t**)TSC_GC_MALLOC(tsc_alloc_size((size_t)(params->len), sizeof(tsc_str_t*)));
    size_t total = params->len > 0 ? params->len - 1 : 0;
    for (size_t i = 0; i < params->len; i++) {
        names[i] = url_query_encode(params->items[i].name);
        values[i] = url_query_encode(params->items[i].value);
        total += names[i]->len + 1 + values[i]->len;
    }
    tsc_str_t* out = str_alloc(total);
    char* w = (char*)out->data;
    size_t j = 0;
    for (size_t i = 0; i < params->len; i++) {
        if (i > 0) w[j++] = '&';
        memcpy(w + j, names[i]->data, names[i]->len);
        j += names[i]->len;
        w[j++] = '=';
        memcpy(w + j, values[i]->data, values[i]->len);
        j += values[i]->len;
    }
    return out;
}

tsc_array_t* tsc_url_search_params_keys(const tsc_url_search_params_t* params) {
    tsc_array_t* a = tsc_array_new(sizeof(tsc_str_t*), params->len ? params->len : 1);
    for (size_t i = 0; i < params->len; i++) {
        ((tsc_str_t**)a->data)[i] = params->items[i].name;
    }
    a->len = params->len;
    return a;
}

tsc_array_t* tsc_url_search_params_values(const tsc_url_search_params_t* params) {
    tsc_array_t* a = tsc_array_new(sizeof(tsc_str_t*), params->len ? params->len : 1);
    for (size_t i = 0; i < params->len; i++) {
        ((tsc_str_t**)a->data)[i] = params->items[i].value;
    }
    a->len = params->len;
    return a;
}

tsc_array_t* tsc_url_search_params_entries(const tsc_url_search_params_t* params) {
    tsc_array_t* a = tsc_array_new(sizeof(tsc_object_entry_t), params->len ? params->len : 1);
    tsc_object_entry_t* entries = (tsc_object_entry_t*)a->data;
    for (size_t i = 0; i < params->len; i++) {
        tsc_object_entry_store(&entries[i], 0.0, tsc_value_string(params->items[i].name));
        tsc_object_entry_store(&entries[i], 1.0, tsc_value_string(params->items[i].value));
    }
    a->len = params->len;
    return a;
}

void tsc_url_search_params_sort(tsc_url_search_params_t* params) {
    if (!params || params->len <= 1) return;
    for (size_t i = 1; i < params->len; i++) {
        tsc_url_search_param_t key = params->items[i];
        size_t j = i;
        while (j > 0 && tsc_str_cmp(params->items[j - 1].name, key.name) > 0) {
            params->items[j] = params->items[j - 1];
            j--;
        }
        params->items[j] = key;
    }
}


int tsc_dns_lookup_ai_flags(double hints) {
    if (isnan(hints) || isinf(hints)) return 0;
    int flags = (int)hints;
    int out = 0;
#ifdef AI_V4MAPPED
    if ((flags & 8) != 0) out |= AI_V4MAPPED;
#endif
#ifdef AI_ALL
    if ((flags & 16) != 0) out |= AI_ALL;
#endif
#ifdef AI_ADDRCONFIG
    if ((flags & 32) != 0) out |= AI_ADDRCONFIG;
#endif
    return out;
}

static const char* tsc_dns_default_result_order = "verbatim";

static const char* tsc_dns_effective_result_order(double order_value) {
    if (order_value == 1.0) return "verbatim";
    if (order_value == 2.0) return "ipv4first";
    if (order_value == 3.0) return "ipv6first";
    return tsc_dns_default_result_order;
}

static bool tsc_dns_addrinfo_entry(struct addrinfo* cur, tsc_str_t** address, double* family) {
    char buf[INET6_ADDRSTRLEN];
    void* src = NULL;
    if (cur->ai_family == AF_INET) {
        src = &((struct sockaddr_in*)cur->ai_addr)->sin_addr;
        *family = 4.0;
    } else if (cur->ai_family == AF_INET6) {
        src = &((struct sockaddr_in6*)cur->ai_addr)->sin6_addr;
        *family = 6.0;
    } else {
        return false;
    }
    if (!src || !inet_ntop(cur->ai_family, src, buf, sizeof(buf))) return false;
    *address = tsc_str_from_cstr(buf);
    return true;
}

static void tsc_dns_lookup_all_append_family(tsc_array_t* addresses, struct addrinfo* result, int wanted_family) {
    for (struct addrinfo* cur = result; cur; cur = cur->ai_next) {
        if (wanted_family != AF_UNSPEC && cur->ai_family != wanted_family) continue;
        tsc_str_t* address = NULL;
        double resolved_family = 0.0;
        if (tsc_dns_addrinfo_entry(cur, &address, &resolved_family)) {
            tsc_object_t* entry = tsc_object_new();
            tsc_object_set(entry, tsc_str_from_lit("address", 7), tsc_value_string(address));
            tsc_object_set(entry, tsc_str_from_lit("family", 6), tsc_value_num(resolved_family));
            tsc_value_t boxed = tsc_value_object(entry);
            tsc_array_push_raw(addresses, &boxed);
        }
    }
}

tsc_str_t* tsc_dns_get_default_result_order(void) {
    return tsc_str_from_cstr(tsc_dns_default_result_order);
}

void tsc_dns_set_default_result_order(tsc_str_t* order) {
    if (!order) {
        tsc_throw_str(tsc_str_from_cstr("dns.setDefaultResultOrder: order required"));
        return;
    }
    if (tsc_str_eq(order, tsc_str_from_lit("verbatim", 8))) {
        tsc_dns_default_result_order = "verbatim";
        return;
    }
    if (tsc_str_eq(order, tsc_str_from_lit("ipv4first", 9))) {
        tsc_dns_default_result_order = "ipv4first";
        return;
    }
    if (tsc_str_eq(order, tsc_str_from_lit("ipv6first", 9))) {
        tsc_dns_default_result_order = "ipv6first";
        return;
    }
    tsc_throw_str(tsc_str_from_cstr("dns.setDefaultResultOrder: invalid order"));
}

tsc_dns_lookup_result_t tsc_dns_lookup(tsc_str_t* hostname, double family, double hints_value, double order_value) {
    tsc_os_text_check(hostname, "argument 'hostname'", TSC_OS_TEXT_STRING);
    tsc_dns_lookup_result_t out;
    out.error = NULL;
    out.address = NULL;
    out.family = 0.0;
    if (!hostname) {
        out.error = tsc_str_from_lit("dns.lookup: hostname required", 29);
        return out;
    }
    int ai_family = AF_UNSPEC;
    if (family == 4.0) {
        ai_family = AF_INET;
    } else if (family == 6.0) {
        ai_family = AF_INET6;
    } else if (family != 0.0) {
        out.error = tsc_str_from_lit("dns.lookup: unsupported family", 30);
        return out;
    }
    char* host = cstr_dup(hostname);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = ai_family;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = tsc_dns_lookup_ai_flags(hints_value);
    struct addrinfo* result = NULL;
    int rc = tsc_net_guarded_getaddrinfo(host, NULL, &hints, &result);
    free(host);
    if (rc != 0) {
        out.error = tsc_str_from_cstr(gai_strerror(rc));
        return out;
    }
    const char* order = tsc_dns_effective_result_order(order_value);
    int passes[2] = { AF_UNSPEC, AF_UNSPEC };
    size_t pass_count = 1;
    if (strcmp(order, "ipv4first") == 0) {
        passes[0] = AF_INET;
        passes[1] = AF_INET6;
        pass_count = 2;
    } else if (strcmp(order, "ipv6first") == 0) {
        passes[0] = AF_INET6;
        passes[1] = AF_INET;
        pass_count = 2;
    }
    for (size_t pass = 0; pass < pass_count && !out.address; pass++) {
        for (struct addrinfo* cur = result; cur; cur = cur->ai_next) {
            if (passes[pass] != AF_UNSPEC && cur->ai_family != passes[pass]) continue;
            if (tsc_dns_addrinfo_entry(cur, &out.address, &out.family)) break;
        }
    }
    freeaddrinfo(result);
    if (!out.address) {
        out.error = tsc_str_from_lit("dns.lookup: no address found", 28);
    }
    return out;
}

tsc_dns_lookup_all_result_t tsc_dns_lookup_all(tsc_str_t* hostname, double family, double hints_value, double order_value) {
    tsc_os_text_check(hostname, "argument 'hostname'", TSC_OS_TEXT_STRING);
    tsc_dns_lookup_all_result_t out;
    out.error = NULL;
    out.addresses = NULL;
    if (!hostname) {
        out.error = tsc_str_from_lit("dns.lookup: hostname required", 29);
        return out;
    }
    int ai_family = AF_UNSPEC;
    if (family == 4.0) {
        ai_family = AF_INET;
    } else if (family == 6.0) {
        ai_family = AF_INET6;
    } else if (family != 0.0) {
        out.error = tsc_str_from_lit("dns.lookup: unsupported family", 30);
        return out;
    }
    char* host = cstr_dup(hostname);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = ai_family;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = tsc_dns_lookup_ai_flags(hints_value);
    struct addrinfo* result = NULL;
    int rc = tsc_net_guarded_getaddrinfo(host, NULL, &hints, &result);
    free(host);
    if (rc != 0) {
        out.error = tsc_str_from_cstr(gai_strerror(rc));
        return out;
    }
    out.addresses = tsc_array_new(sizeof(tsc_value_t), 4);
    const char* order = tsc_dns_effective_result_order(order_value);
    if (strcmp(order, "ipv4first") == 0) {
        tsc_dns_lookup_all_append_family(out.addresses, result, AF_INET);
        tsc_dns_lookup_all_append_family(out.addresses, result, AF_INET6);
    } else if (strcmp(order, "ipv6first") == 0) {
        tsc_dns_lookup_all_append_family(out.addresses, result, AF_INET6);
        tsc_dns_lookup_all_append_family(out.addresses, result, AF_INET);
    } else {
        tsc_dns_lookup_all_append_family(out.addresses, result, AF_UNSPEC);
    }
    freeaddrinfo(result);
    if (out.addresses->len == 0) {
        out.error = tsc_str_from_lit("dns.lookup: no address found", 28);
    }
    return out;
}

static void tsc_dns_resolve_any_append_family(tsc_array_t* records, struct addrinfo* result, int wanted_family) {
    for (struct addrinfo* cur = result; cur; cur = cur->ai_next) {
        if (wanted_family != AF_UNSPEC && cur->ai_family != wanted_family) continue;
        tsc_str_t* address = NULL;
        double family = 0.0;
        if (!tsc_dns_addrinfo_entry(cur, &address, &family)) continue;
        tsc_object_t* entry = tsc_object_new();
        tsc_object_set(entry, tsc_str_from_lit("type", 4), tsc_value_string(
            cur->ai_family == AF_INET ? tsc_str_from_lit("A", 1) : tsc_str_from_lit("AAAA", 4)
        ));
        tsc_object_set(entry, tsc_str_from_lit("address", 7), tsc_value_string(address));
        tsc_object_set(entry, tsc_str_from_lit("family", 6), tsc_value_num(family));
        tsc_value_t boxed = tsc_value_object(entry);
        tsc_array_push_raw(records, &boxed);
    }
}

tsc_dns_lookup_all_result_t tsc_dns_resolve_any(tsc_str_t* hostname) {
    tsc_os_text_check(hostname, "argument 'hostname'", TSC_OS_TEXT_STRING);
    tsc_dns_lookup_all_result_t out;
    out.error = NULL;
    out.addresses = NULL;
    if (!hostname) {
        out.error = tsc_str_from_lit("dns.resolveAny: hostname required", 33);
        return out;
    }
    char* host = cstr_dup(hostname);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = 0;
    struct addrinfo* result = NULL;
    int rc = tsc_net_guarded_getaddrinfo(host, NULL, &hints, &result);
    free(host);
    if (rc != 0) {
        out.error = tsc_str_from_cstr(gai_strerror(rc));
        return out;
    }
    out.addresses = tsc_array_new(sizeof(tsc_value_t), 4);
    const char* order = tsc_dns_effective_result_order(0.0);
    if (strcmp(order, "ipv4first") == 0) {
        tsc_dns_resolve_any_append_family(out.addresses, result, AF_INET);
        tsc_dns_resolve_any_append_family(out.addresses, result, AF_INET6);
    } else if (strcmp(order, "ipv6first") == 0) {
        tsc_dns_resolve_any_append_family(out.addresses, result, AF_INET6);
        tsc_dns_resolve_any_append_family(out.addresses, result, AF_INET);
    } else {
        tsc_dns_resolve_any_append_family(out.addresses, result, AF_UNSPEC);
    }
    freeaddrinfo(result);
    if (out.addresses->len == 0) {
        out.error = tsc_str_from_lit("dns.resolveAny: no address record found", 39);
    }
    return out;
}

static void tsc_dns_resolve_ttl_append_record(
    tsc_array_t* records,
    const char* address,
    unsigned long ttl
) {
    tsc_object_t* entry = tsc_object_new();
    tsc_object_set(entry, tsc_str_from_lit("address", 7), tsc_value_string(tsc_str_from_cstr(address)));
    tsc_object_set(entry, tsc_str_from_lit("ttl", 3), tsc_value_num((double)ttl));
    tsc_value_t boxed = tsc_value_object(entry);
    tsc_array_push_raw(records, &boxed);
}

static bool tsc_dns_resolve_ttl_query(
    tsc_str_t* hostname,
    int wanted_family,
    tsc_array_t* records
) {
    char* host = cstr_dup(hostname);
    unsigned char answer[65536];
    int rrtype = wanted_family == AF_INET ? ns_t_a : ns_t_aaaa;
    int answer_len = tsc_net_guarded_res_query(host, ns_c_in, rrtype, answer, sizeof(answer));
    free(host);
    if (answer_len < 0) return false;

    ns_msg message;
    if (ns_initparse(answer, answer_len, &message) < 0) return false;
    int answer_count = ns_msg_count(message, ns_s_an);
    char address[INET6_ADDRSTRLEN];
    for (int i = 0; i < answer_count; i++) {
        ns_rr record;
        if (ns_parserr(&message, ns_s_an, i, &record) < 0) continue;
        if (ns_rr_type(record) != rrtype) continue;
        const u_char* data = ns_rr_rdata(record);
        size_t expected_len = wanted_family == AF_INET ? sizeof(struct in_addr) : sizeof(struct in6_addr);
        if (ns_rr_rdlen(record) != expected_len) continue;
        if (!inet_ntop(wanted_family, data, address, sizeof(address))) continue;
        tsc_dns_resolve_ttl_append_record(records, address, ns_rr_ttl(record));
    }
    return records->len > 0;
}

static tsc_dns_resolve_ttl_result_t tsc_dns_resolve_with_ttl(
    tsc_str_t* hostname,
    int wanted_family,
    const char* required_label,
    const char* not_found_label
) {
    tsc_dns_resolve_ttl_result_t out;
    out.error = NULL;
    out.addresses = NULL;
    if (!hostname) {
        out.error = tsc_str_from_cstr(required_label);
        return out;
    }

    out.addresses = tsc_array_new(sizeof(tsc_value_t), 4);
    if (tsc_dns_resolve_ttl_query(hostname, wanted_family, out.addresses)) return out;

    char* host = cstr_dup(hostname);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = wanted_family;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = 0;
    struct addrinfo* result = NULL;
    int rc = tsc_net_guarded_getaddrinfo(host, NULL, &hints, &result);
    free(host);
    if (rc != 0) {
        out.error = tsc_str_from_cstr(gai_strerror(rc));
        return out;
    }
    char address[INET6_ADDRSTRLEN];
    for (struct addrinfo* cur = result; cur; cur = cur->ai_next) {
        void* src = NULL;
        if (wanted_family == AF_INET && cur->ai_family == AF_INET) {
            src = &((struct sockaddr_in*)cur->ai_addr)->sin_addr;
        } else if (wanted_family == AF_INET6 && cur->ai_family == AF_INET6) {
            src = &((struct sockaddr_in6*)cur->ai_addr)->sin6_addr;
        }
        if (src && inet_ntop(wanted_family, src, address, sizeof(address))) {
            tsc_dns_resolve_ttl_append_record(out.addresses, address, 0UL);
        }
    }
    freeaddrinfo(result);
    if (out.addresses->len == 0) {
        out.error = tsc_str_from_cstr(not_found_label);
    }
    return out;
}

tsc_dns_resolve_ttl_result_t tsc_dns_resolve4_ttl(tsc_str_t* hostname) {
    tsc_os_text_check(hostname, "argument 'hostname'", TSC_OS_TEXT_STRING);
    return tsc_dns_resolve_with_ttl(
        hostname,
        AF_INET,
        "dns.resolve4: hostname required",
        "dns.resolve4: no address found"
    );
}

tsc_dns_resolve_ttl_result_t tsc_dns_resolve6_ttl(tsc_str_t* hostname) {
    tsc_os_text_check(hostname, "argument 'hostname'", TSC_OS_TEXT_STRING);
    return tsc_dns_resolve_with_ttl(
        hostname,
        AF_INET6,
        "dns.resolve6: hostname required",
        "dns.resolve6: no address found"
    );
}

tsc_dns_resolve4_result_t tsc_dns_resolve4(tsc_str_t* hostname) {
    tsc_os_text_check(hostname, "argument 'hostname'", TSC_OS_TEXT_STRING);
    tsc_dns_resolve4_result_t out;
    out.error = NULL;
    out.addresses = NULL;
    if (!hostname) {
        out.error = tsc_str_from_lit("dns.resolve4: hostname required", 31);
        return out;
    }
    char* host = cstr_dup(hostname);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = 0;
    struct addrinfo* result = NULL;
    int rc = tsc_net_guarded_getaddrinfo(host, NULL, &hints, &result);
    free(host);
    if (rc != 0) {
        out.error = tsc_str_from_cstr(gai_strerror(rc));
        return out;
    }
    out.addresses = tsc_array_new(sizeof(tsc_str_t*), 4);
    char buf[INET6_ADDRSTRLEN];
    for (struct addrinfo* cur = result; cur; cur = cur->ai_next) {
        void* src = NULL;
        if (cur->ai_family == AF_INET) {
            src = &((struct sockaddr_in*)cur->ai_addr)->sin_addr;
        }
        if (src && inet_ntop(cur->ai_family, src, buf, sizeof(buf))) {
            tsc_str_t* s = tsc_str_from_cstr(buf);
            tsc_array_push_raw(out.addresses, &s);
        }
    }
    freeaddrinfo(result);
    if (out.addresses->len == 0) {
        out.error = tsc_str_from_lit("dns.resolve4: no address found", 30);
    }
    return out;
}

tsc_dns_resolve6_result_t tsc_dns_resolve6(tsc_str_t* hostname) {
    tsc_os_text_check(hostname, "argument 'hostname'", TSC_OS_TEXT_STRING);
    tsc_dns_resolve6_result_t out;
    out.error = NULL;
    out.addresses = NULL;
    if (!hostname) {
        out.error = tsc_str_from_lit("dns.resolve6: hostname required", 31);
        return out;
    }
    char* host = cstr_dup(hostname);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET6;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = 0;
    struct addrinfo* result = NULL;
    int rc = tsc_net_guarded_getaddrinfo(host, NULL, &hints, &result);
    free(host);
    if (rc != 0) {
        out.error = tsc_str_from_cstr(gai_strerror(rc));
        return out;
    }
    out.addresses = tsc_array_new(sizeof(tsc_str_t*), 4);
    char buf[INET6_ADDRSTRLEN];
    for (struct addrinfo* cur = result; cur; cur = cur->ai_next) {
        void* src = NULL;
        if (cur->ai_family == AF_INET6) {
            src = &((struct sockaddr_in6*)cur->ai_addr)->sin6_addr;
        }
        if (src && inet_ntop(cur->ai_family, src, buf, sizeof(buf))) {
            tsc_str_t* s = tsc_str_from_cstr(buf);
            tsc_array_push_raw(out.addresses, &s);
        }
    }
    freeaddrinfo(result);
    if (out.addresses->len == 0) {
        out.error = tsc_str_from_lit("dns.resolve6: no address found", 30);
    }
    return out;
}

tsc_dns_resolve_ptr_result_t tsc_dns_resolve_ptr(tsc_str_t* address) {
    tsc_os_text_check(address, "argument 'ip'", TSC_OS_TEXT_STRING);
    tsc_dns_resolve_ptr_result_t out;
    out.error = NULL;
    out.addresses = NULL;
    if (!address) {
        out.error = tsc_str_from_cstr("dns.resolve PTR: address required");
        return out;
    }

    char* ip_str = cstr_dup(address);
    struct in_addr in4_addr;
    struct in6_addr in6_addr;
    struct sockaddr* sa_ptr = NULL;
    socklen_t sa_len = 0;
    struct sockaddr_in sa4;
    struct sockaddr_in6 sa6;

    if (inet_pton(AF_INET, ip_str, &in4_addr) == 1) {
        memset(&sa4, 0, sizeof(sa4));
        sa4.sin_family = AF_INET;
        sa4.sin_addr = in4_addr;
        sa_ptr = (struct sockaddr*)&sa4;
        sa_len = sizeof(sa4);
    } else if (inet_pton(AF_INET6, ip_str, &in6_addr) == 1) {
        memset(&sa6, 0, sizeof(sa6));
        sa6.sin6_family = AF_INET6;
        sa6.sin6_addr = in6_addr;
        sa_ptr = (struct sockaddr*)&sa6;
        sa_len = sizeof(sa6);
    }

    if (!sa_ptr) {
        free(ip_str);
        out.error = tsc_str_from_cstr("dns.resolve PTR: invalid IP address");
        return out;
    }

    char host[NI_MAXHOST];
    int rc = tsc_net_guarded_getnameinfo(sa_ptr, sa_len, host, sizeof(host), NULL, 0, NI_NAMEREQD);
    free(ip_str);
    if (rc != 0) {
        out.error = tsc_str_from_cstr(gai_strerror(rc));
        return out;
    }

    out.addresses = tsc_array_new(sizeof(tsc_str_t*), 1);
    tsc_str_t* hostname = tsc_str_from_cstr(host);
    tsc_array_push_raw(out.addresses, &hostname);
    return out;
}

tsc_dns_resolve_cname_result_t tsc_dns_resolve_cname(tsc_str_t* hostname) {
    tsc_os_text_check(hostname, "argument 'hostname'", TSC_OS_TEXT_STRING);
    tsc_dns_resolve_cname_result_t out;
    out.error = NULL;
    out.addresses = NULL;
    if (!hostname) {
        out.error = tsc_str_from_cstr("dns.resolveCname: hostname required");
        return out;
    }

    char* host = cstr_dup(hostname);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_CANONNAME;
    struct addrinfo* result = NULL;
    int rc = tsc_net_guarded_getaddrinfo(host, NULL, &hints, &result);
    free(host);
    if (rc != 0) {
        out.error = tsc_str_from_cstr(gai_strerror(rc));
        return out;
    }

    tsc_str_t* canonical = NULL;
    for (struct addrinfo* cur = result; cur; cur = cur->ai_next) {
        if (cur->ai_canonname && cur->ai_canonname[0] != '\0') {
            canonical = tsc_str_from_cstr(cur->ai_canonname);
            break;
        }
    }
    freeaddrinfo(result);
    if (!canonical) {
        out.error = tsc_str_from_cstr("dns.resolveCname: no canonical name found");
        return out;
    }

    out.addresses = tsc_array_new(sizeof(tsc_str_t*), 1);
    tsc_array_push_raw(out.addresses, &canonical);
    return out;
}

tsc_dns_lookup_service_result_t tsc_dns_lookup_service(tsc_str_t* address, double port) {
    tsc_os_text_check(address, "argument 'address'", TSC_OS_TEXT_FLAGS);
    tsc_dns_lookup_service_result_t out;
    out.error = NULL;
    out.hostname = NULL;
    out.service = NULL;
    if (!address) {
        out.error = tsc_str_from_lit("dns.lookupService: address required", 35);
        return out;
    }
    int p = (int)port;
    if (p < 0 || p > 65535) {
        out.error = tsc_str_from_lit("dns.lookupService: invalid port", 31);
        return out;
    }
    char* ip_str = cstr_dup(address);
    struct in_addr in4_addr;
    struct in6_addr in6_addr;
    struct sockaddr* sa_ptr = NULL;
    socklen_t sa_len = 0;
    struct sockaddr_in sa4;
    struct sockaddr_in6 sa6;

    if (inet_pton(AF_INET, ip_str, &in4_addr) == 1) {
        memset(&sa4, 0, sizeof(sa4));
        sa4.sin_family = AF_INET;
        sa4.sin_port = htons((uint16_t)p);
        sa4.sin_addr = in4_addr;
        sa_ptr = (struct sockaddr*)&sa4;
        sa_len = sizeof(sa4);
    } else if (inet_pton(AF_INET6, ip_str, &in6_addr) == 1) {
        memset(&sa6, 0, sizeof(sa6));
        sa6.sin6_family = AF_INET6;
        sa6.sin6_port = htons((uint16_t)p);
        sa6.sin6_addr = in6_addr;
        sa_ptr = (struct sockaddr*)&sa6;
        sa_len = sizeof(sa6);
    }

    if (!sa_ptr) {
        free(ip_str);
        out.error = tsc_str_from_lit("dns.lookupService: invalid IP address", 37);
        return out;
    }

    char host[NI_MAXHOST];
    char serv[NI_MAXSERV];
    int rc = tsc_net_guarded_getnameinfo(sa_ptr, sa_len, host, sizeof(host), serv, sizeof(serv), 0);
    free(ip_str);

    if (rc != 0) {
        out.error = tsc_str_from_cstr(gai_strerror(rc));
        return out;
    }

    out.hostname = tsc_str_from_cstr(host);
    out.service = tsc_str_from_cstr(serv);
    return out;
}

bool tsc_net_is_ipv4(tsc_str_t* input) {
    if (!input || !tsc_os_text_valid(input)) return false;
    char* cstr = cstr_dup(input);
    struct in_addr addr4;
    int ok = inet_pton(AF_INET, cstr, &addr4) == 1;
    free(cstr);
    return ok;
}

bool tsc_net_is_ipv6(tsc_str_t* input) {
    if (!input || !tsc_os_text_valid(input)) return false;
    char* cstr = cstr_dup(input);
    struct in6_addr addr6;
    int ok = inet_pton(AF_INET6, cstr, &addr6) == 1;
    free(cstr);
    return ok;
}

double tsc_net_is_ip(tsc_str_t* input) {
    if (tsc_net_is_ipv4(input)) return 4.0;
    if (tsc_net_is_ipv6(input)) return 6.0;
    return 0.0;
}

static bool tsc_http_is_token_char(unsigned char c) {
    if (c <= 0x20 || c >= 0x7f) return false;
    switch (c) {
        case '(': case ')': case '<': case '>': case '@': case ',': case ';':
        case ':': case '\\': case '"': case '/': case '[': case ']': case '?':
        case '=': case '{': case '}':
            return false;
        default:
            return true;
    }
}

void tsc_http_validate_header_name(const tsc_str_t* name) {
    if (!name || name->len == 0) {
        tsc_throw_str(tsc_str_from_cstr("http.validateHeaderName: invalid HTTP token"));
        return;
    }
    for (size_t i = 0; i < name->len; i++) {
        if (!tsc_http_is_token_char((unsigned char)name->data[i])) {
            tsc_throw_str(tsc_str_from_cstr("http.validateHeaderName: invalid HTTP token"));
            return;
        }
    }
}

void tsc_http_validate_header_value(const tsc_str_t* name, const tsc_str_t* value) {
    (void)name;
    if (!value) return;
    for (size_t i = 0; i < value->len; i++) {
        unsigned char c = (unsigned char)value->data[i];
        if ((c <= 0x1f && c != '\t') || c == 0x7f) {
            tsc_throw_str(tsc_str_from_cstr("http.validateHeaderValue: invalid character in header content"));
            return;
        }
    }
}

tsc_value_t tsc_net_socket_address_new(tsc_value_t options) {
    tsc_object_t* obj = tsc_object_new();

    tsc_str_t* address = NULL;
    tsc_str_t* family = tsc_str_from_lit("ipv4", 4);
    double port = 0.0;
    double flowlabel = 0.0;

    if (!tsc_value_is_nullish(options)) {
        tsc_value_t fam_val = tsc_value_get_prop(options, tsc_str_from_lit("family", 6));
        if (!tsc_value_is_undefined(fam_val)) {
            tsc_str_t* f_str = tsc_value_to_string(fam_val);
            if (f_str && (strcmp(f_str->data, "ipv6") == 0 || strcmp(f_str->data, "IPv6") == 0 || strcmp(f_str->data, "IPV6") == 0)) {
                family = tsc_str_from_lit("ipv6", 4);
            } else {
                family = tsc_str_from_lit("ipv4", 4);
            }
        }

        tsc_value_t addr_val = tsc_value_get_prop(options, tsc_str_from_lit("address", 7));
        if (!tsc_value_is_undefined(addr_val)) {
            address = tsc_value_to_string(addr_val);
        }

        tsc_value_t port_val = tsc_value_get_prop(options, tsc_str_from_lit("port", 4));
        if (!tsc_value_is_undefined(port_val)) {
            port = tsc_value_as_num(port_val);
            if (isnan(port) || port < 0.0 || port > 65535.0) {
                tsc_throw_str(tsc_str_from_cstr("RangeError: Port should be >= 0 and < 65536"));
                return tsc_value_undefined();
            }
        }

        tsc_value_t flow_val = tsc_value_get_prop(options, tsc_str_from_lit("flowlabel", 9));
        if (!tsc_value_is_undefined(flow_val)) {
            flowlabel = tsc_value_as_num(flow_val);
            if (isnan(flowlabel) || flowlabel < 0.0 || flowlabel > 4294967295.0) {
                tsc_throw_str(tsc_str_from_cstr("RangeError: flowlabel should be >= 0 and < 4294967296"));
                return tsc_value_undefined();
            }
        }
    }

    if (!address) {
        if (strcmp(family->data, "ipv6") == 0) {
            address = tsc_str_from_lit("::", 2);
        } else {
            address = tsc_str_from_lit("127.0.0.1", 9);
        }
    }

    tsc_object_set(obj, tsc_str_from_lit("address", 7), tsc_value_string(address));
    tsc_object_set(obj, tsc_str_from_lit("family", 6), tsc_value_string(family));
    tsc_object_set(obj, tsc_str_from_lit("port", 4), tsc_value_num(port));
    tsc_object_set(obj, tsc_str_from_lit("flowlabel", 9), tsc_value_num(flowlabel));

    return tsc_value_object(obj);
}

tsc_value_t tsc_net_socket_address_parse(tsc_str_t* input) {
    if (!input || input->len == 0 || !tsc_os_text_valid(input) || input->len > INT_MAX - 1) {
        return tsc_value_undefined();
    }

    char* cstr = cstr_dup(input);
    int len = (int)input->len;

    char* address_buf = malloc(len + 1);
    int address_len = 0;
    double port = 0.0;
    tsc_str_t* family = NULL;

    bool parsed = false;

    if (cstr[0] == '[') {
        char* end_bracket = strchr(cstr, ']');
        if (end_bracket) {
            int ip_len = (int)(end_bracket - (cstr + 1));
            if (ip_len > 0) {
                memcpy(address_buf, cstr + 1, ip_len);
                address_buf[ip_len] = '\0';

                char* after = end_bracket + 1;
                if (*after == '\0') {
                    port = 0.0;
                    parsed = true;
                } else if (*after == ':') {
                    char* endptr;
                    double p = strtod(after + 1, &endptr);
                    if (endptr != after + 1 && *endptr == '\0' && p >= 0.0 && p <= 65535.0) {
                        port = p;
                        parsed = true;
                    }
                }
            }
        }

        if (parsed) {
            struct in6_addr addr6;
            if (inet_pton(AF_INET6, address_buf, &addr6) == 1) {
                family = tsc_str_from_lit("ipv6", 4);
                address_len = (int)strlen(address_buf);
            } else {
                parsed = false;
            }
        }
    } else {
        int colon_count = 0;
        char* p = cstr;
        while (*p) {
            if (*p == ':') colon_count++;
            p++;
        }

        if (colon_count >= 2) {
            strcpy(address_buf, cstr);
            struct in6_addr addr6;
            if (inet_pton(AF_INET6, address_buf, &addr6) == 1) {
                family = tsc_str_from_lit("ipv6", 4);
                port = 0.0;
                parsed = true;
            }
        } else if (colon_count == 1) {
            char* colon = strchr(cstr, ':');
            int ip_len = (int)(colon - cstr);
            if (ip_len > 0) {
                memcpy(address_buf, cstr, ip_len);
                address_buf[ip_len] = '\0';

                char* endptr;
                double p_val = strtod(colon + 1, &endptr);
                if (endptr != colon + 1 && *endptr == '\0' && p_val >= 0.0 && p_val <= 65535.0) {
                    struct in_addr addr4;
                    if (inet_pton(AF_INET, address_buf, &addr4) == 1) {
                        family = tsc_str_from_lit("ipv4", 4);
                        port = p_val;
                        parsed = true;
                    }
                }
            }
        } else {
            strcpy(address_buf, cstr);
            struct in_addr addr4;
            struct in6_addr addr6;
            if (inet_pton(AF_INET, address_buf, &addr4) == 1) {
                family = tsc_str_from_lit("ipv4", 4);
                port = 0.0;
                parsed = true;
            } else if (inet_pton(AF_INET6, address_buf, &addr6) == 1) {
                family = tsc_str_from_lit("ipv6", 4);
                port = 0.0;
                parsed = true;
            }
        }
    }

    free(cstr);

    if (!parsed) {
        free(address_buf);
        return tsc_value_undefined();
    }

    tsc_object_t* obj = tsc_object_new();
    tsc_object_set(obj, tsc_str_from_lit("address", 7), tsc_value_string(tsc_str_from_cstr(address_buf)));
    tsc_object_set(obj, tsc_str_from_lit("family", 6), tsc_value_string(family));
    tsc_object_set(obj, tsc_str_from_lit("port", 4), tsc_value_num(port));
    tsc_object_set(obj, tsc_str_from_lit("flowlabel", 9), tsc_value_num(0.0));

    free(address_buf);
    return tsc_value_object(obj);
}

/* ---------------- net TCP sockets and servers ---------------- */

typedef struct tsc_net_server tsc_net_server_t;
typedef struct tsc_net_write_request tsc_net_write_request_t;

#define TSC_NET_SOCKET_HIGH_WATER_MARK ((size_t)16384)

struct tsc_net_write_request {
    tsc_net_write_request_t* next;
    uint8_t* data;
    size_t len;
    size_t offset;
    tsc_value_t callback;
};

typedef struct tsc_net_socket {
    tsc_child_event_target_t event;
    int fd;
    bool connecting;
    bool destroyed;
    bool encoding_utf8;
    bool writable_ended;
    bool readable_ended;
    bool read_paused;
    bool connect_emitted;
    bool close_emitted;
    bool finish_emitted;
    bool tls;
    bool tls_server;
    bool client_socket;
    bool tls_handshake_complete;
    bool tls_want_write;
    SSL_CTX* tls_ctx;
    SSL* tls_ssl;
    uint64_t bytes_read;
    uint64_t bytes_written;
    tsc_net_write_request_t* write_head;
    tsc_net_write_request_t* write_tail;
    size_t writable_length;
    bool writable_need_drain;
    bool end_requested;
    tsc_value_t end_callback;
    double idle_timeout_timer;
    double idle_timeout_ms;
    double poll_timer;
    bool refed;
    tsc_value_t abort_signal;
    void* abort_signal_root;
    bool abort_requested;
    tsc_net_server_t* server;
} tsc_net_socket_t;

struct tsc_net_server {
    tsc_child_event_target_t event;
    int fd;
    bool listening;
    bool close_requested;
    bool close_emitted;
    bool listening_emitted;
    bool refed;
    SSL_CTX* tls_ctx;
    double poll_timer;
    uint64_t connection_count;
    tsc_value_t abort_signal;
    void* abort_signal_root;
    bool abort_requested;
};

static void tsc_net_server_refresh_props(tsc_net_server_t* server) {
    if (!server || !server->event.value) return;
    tsc_value_set_prop(server->event.value, tsc_str_from_lit("listening", 9), tsc_value_bool(server->listening));
    tsc_value_set_prop(server->event.value, tsc_str_from_lit("connections", 11), tsc_value_num((double)server->connection_count));
}

typedef struct {
    tsc_net_server_t* server;
    tsc_value_t callback;
} tsc_net_server_connections_request_t;

static void tsc_net_server_get_connections_deferred(void* env) {
    tsc_net_server_connections_request_t* request = (tsc_net_server_connections_request_t*)env;
    if (!request || !tsc_value_is_callable(request->callback)) return;
    tsc_array_t* callback_args = tsc_array_new(sizeof(tsc_value_t), 2);
    tsc_array_push_value(callback_args, tsc_value_null());
    tsc_array_push_value(callback_args, tsc_value_num(request->server ? (double)request->server->connection_count : 0.0));
    (void)tsc_value_apply_function(request->callback, tsc_value_undefined(), tsc_value_array(callback_args));
}

static void tsc_net_socket_poll(void* env);
static void tsc_net_server_poll(void* env);
static void tsc_net_socket_timeout(void* env);
static void tsc_net_socket_reset_idle_timer(tsc_net_socket_t* socket);
static void tsc_net_socket_flush_writes(tsc_net_socket_t* socket);
static void tsc_net_socket_invoke_callback(tsc_value_t callback);

static void tsc_net_register_listener(tsc_child_event_target_t* target, const char* event_name, tsc_value_t fn, bool once) {
    if (!target || !target->emitter || !tsc_value_is_callable(fn)) return;
    tsc_child_listener_env_t* listener = (tsc_child_listener_env_t*)TSC_GC_MALLOC(sizeof(tsc_child_listener_env_t));
    listener->fn = fn;
    listener->receiver = target->value;
    tsc_event_emitter_on(target->emitter, tsc_str_from_cstr(event_name), tsc_child_dynamic_listener, listener, (void*)(uintptr_t)fn, once, false);
}

static bool tsc_net_set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static bool tsc_net_resolve_ipv4(const tsc_str_t* host, struct in_addr* out) {
    if (!out) return false;
    const tsc_str_t* value = host ? host : tsc_str_from_lit("127.0.0.1", 9);
    char* cstr = cstr_dup(value);
    bool ok = inet_pton(AF_INET, cstr, out) == 1;
    if (!ok) {
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* result = NULL;
        if (tsc_net_guarded_getaddrinfo(cstr, NULL, &hints, &result) == 0 && result) {
            *out = ((struct sockaddr_in*)result->ai_addr)->sin_addr;
            ok = true;
            freeaddrinfo(result);
        }
    }
    free(cstr);
    return ok;
}

static bool tsc_net_resolve_endpoint(const tsc_str_t* host, int family, struct sockaddr_storage* out, socklen_t* out_len) {
    if (!out || !out_len) return false;
    const tsc_str_t* value = host ? host : tsc_str_from_lit("127.0.0.1", 9);
    char* cstr = cstr_dup(value);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* result = NULL;
    bool ok = false;
    if (tsc_net_guarded_getaddrinfo(cstr, NULL, &hints, &result) == 0 && result && result->ai_addrlen <= sizeof(*out)) {
        memset(out, 0, sizeof(*out));
        memcpy(out, result->ai_addr, result->ai_addrlen);
        *out_len = (socklen_t)result->ai_addrlen;
        ok = result->ai_family == AF_INET || result->ai_family == AF_INET6;
    }
    if (result) freeaddrinfo(result);
    free(cstr);
    return ok;
}

static bool tsc_net_endpoint_parts(const struct sockaddr_storage* address, char* text, size_t text_len, const char** family_name, uint16_t* port) {
    if (!address || !text || text_len == 0 || !family_name || !port) return false;
    if (address->ss_family == AF_INET) {
        const struct sockaddr_in* address4 = (const struct sockaddr_in*)address;
        if (!inet_ntop(AF_INET, &address4->sin_addr, text, text_len)) return false;
        *family_name = "IPv4";
        *port = ntohs(address4->sin_port);
        return true;
    }
    if (address->ss_family == AF_INET6) {
        const struct sockaddr_in6* address6 = (const struct sockaddr_in6*)address;
        if (!inet_ntop(AF_INET6, &address6->sin6_addr, text, text_len)) return false;
        *family_name = "IPv6";
        *port = ntohs(address6->sin6_port);
        return true;
    }
    return false;
}

static tsc_value_t tsc_net_endpoint_value(const struct sockaddr_storage* address) {
    char text[INET6_ADDRSTRLEN] = { 0 };
    const char* family_name = "IPv4";
    uint16_t port = 0;
    bool valid = tsc_net_endpoint_parts(address, text, sizeof(text), &family_name, &port);
    bool ipv6 = strcmp(family_name, "IPv6") == 0;
    const char* fallback = ipv6 ? "::" : "0.0.0.0";
    const char* family_value = ipv6 ? "ipv6" : "ipv4";
    tsc_object_t* obj = tsc_object_new();
    tsc_object_set(obj, tsc_str_from_lit("address", 7), tsc_value_string(tsc_str_from_cstr(valid ? text : fallback)));
    tsc_object_set(obj, tsc_str_from_lit("family", 6), tsc_value_string(tsc_str_from_cstr(family_value)));
    tsc_object_set(obj, tsc_str_from_lit("port", 4), tsc_value_num((double)port));
    tsc_object_set(obj, tsc_str_from_lit("flowlabel", 9), tsc_value_num(0.0));
    return tsc_value_object(obj);
}

static void tsc_net_socket_refresh_endpoint_props(tsc_net_socket_t* socket) {
    if (!socket || socket->fd < 0) return;
    struct sockaddr_storage local;
    struct sockaddr_storage remote;
    socklen_t local_len = sizeof(local);
    socklen_t remote_len = sizeof(remote);
    memset(&local, 0, sizeof(local));
    memset(&remote, 0, sizeof(remote));
    if (getsockname(socket->fd, (struct sockaddr*)&local, &local_len) == 0) {
        char text[INET6_ADDRSTRLEN] = { 0 };
        const char* family_name = NULL;
        uint16_t port = 0;
        if (tsc_net_endpoint_parts(&local, text, sizeof(text), &family_name, &port)) {
            tsc_value_set_prop(socket->event.value, tsc_str_from_lit("localAddress", 12), tsc_value_string(tsc_str_from_cstr(text)));
            tsc_value_set_prop(socket->event.value, tsc_str_from_lit("localPort", 9), tsc_value_num((double)port));
            tsc_value_set_prop(socket->event.value, tsc_str_from_lit("localFamily", 11), tsc_value_string(tsc_str_from_cstr(family_name)));
        }
    }
    if (getpeername(socket->fd, (struct sockaddr*)&remote, &remote_len) == 0) {
        char text[INET6_ADDRSTRLEN] = { 0 };
        const char* family_name = NULL;
        uint16_t port = 0;
        if (tsc_net_endpoint_parts(&remote, text, sizeof(text), &family_name, &port)) {
            tsc_value_set_prop(socket->event.value, tsc_str_from_lit("remoteAddress", 13), tsc_value_string(tsc_str_from_cstr(text)));
            tsc_value_set_prop(socket->event.value, tsc_str_from_lit("remotePort", 10), tsc_value_num((double)port));
            tsc_value_set_prop(socket->event.value, tsc_str_from_lit("remoteFamily", 12), tsc_value_string(tsc_str_from_cstr(family_name)));
        }
    }
}

static void tsc_net_socket_refresh_byte_props(tsc_net_socket_t* socket) {
    if (!socket || !socket->event.value) return;
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("bytesRead", 9), tsc_value_num((double)socket->bytes_read));
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("bytesWritten", 12), tsc_value_num((double)socket->bytes_written));
}

static void tsc_net_socket_refresh_state_props(tsc_net_socket_t* socket) {
    if (!socket || !socket->event.value) return;
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("readable", 8), tsc_value_bool(!socket->destroyed && !socket->readable_ended));
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("writable", 8), tsc_value_bool(!socket->destroyed && !socket->writable_ended));
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("readableEnded", 13), tsc_value_bool(socket->readable_ended));
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("writableEnded", 13), tsc_value_bool(socket->writable_ended));
}

static void tsc_net_socket_refresh_write_props(tsc_net_socket_t* socket) {
    if (!socket || !socket->event.value) return;
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("writableHighWaterMark", 21), tsc_value_num((double)TSC_NET_SOCKET_HIGH_WATER_MARK));
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("writableLength", 14), tsc_value_num((double)socket->writable_length));
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("writableNeedDrain", 17), tsc_value_bool(socket->writable_need_drain));
}

static void tsc_net_socket_invoke_callback(tsc_value_t callback) {
    if (!tsc_value_is_callable(callback)) return;
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_value_apply_function(callback, tsc_value_undefined(), tsc_value_array(empty));
}

static void tsc_net_socket_emit_finish(tsc_net_socket_t* socket) {
    if (!socket || socket->finish_emitted || !socket->event.emitter) return;
    socket->finish_emitted = true;
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(socket->event.emitter, tsc_str_from_lit("finish", 6), empty);
}

static void tsc_net_socket_emit_drain(tsc_net_socket_t* socket) {
    if (!socket || !socket->writable_need_drain || !socket->event.emitter) return;
    socket->writable_need_drain = false;
    tsc_net_socket_refresh_write_props(socket);
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(socket->event.emitter, tsc_str_from_lit("drain", 5), empty);
}

static void tsc_net_socket_complete_end(tsc_net_socket_t* socket) {
    if (!socket || !socket->end_requested) return;
    if (socket->fd >= 0 && !socket->writable_ended) {
        (void)shutdown(socket->fd, SHUT_WR);
        socket->writable_ended = true;
        tsc_net_socket_refresh_state_props(socket);
        tsc_net_socket_emit_finish(socket);
    }
    tsc_value_t callback = socket->end_callback;
    socket->end_callback = tsc_value_undefined();
    socket->end_requested = false;
    tsc_net_socket_invoke_callback(callback);
}

static void tsc_net_socket_emit_error(tsc_net_socket_t* socket, int error_number) {
    if (!socket || !socket->event.emitter) return;
    const char* message = strerror(error_number > 0 ? error_number : EIO);
    tsc_child_emit_one_value(socket->event.emitter, "error", tsc_value_string(tsc_str_from_cstr(message)));
}

static tsc_value_t tsc_net_socket_abort_reason(const tsc_net_socket_t* socket) {
    if (!socket || tsc_value_is_nullish(socket->abort_signal)) {
        return tsc_abort_error_value();
    }
    tsc_value_t reason = tsc_value_get_prop(socket->abort_signal, tsc_str_from_lit("reason", 6));
    return tsc_value_is_undefined(reason) ? tsc_abort_error_value() : reason;
}

static void tsc_net_socket_abort(void* env) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (!socket || socket->close_emitted) return;
    socket->abort_requested = true;
}

static tsc_value_t tsc_net_server_abort_reason(const tsc_net_server_t* server) {
    if (!server || tsc_value_is_nullish(server->abort_signal)) {
        return tsc_abort_error_value();
    }
    tsc_value_t reason = tsc_value_get_prop(server->abort_signal, tsc_str_from_lit("reason", 6));
    return tsc_value_is_undefined(reason) ? tsc_abort_error_value() : reason;
}

static void tsc_net_server_abort(void* env) {
    tsc_net_server_t* server = (tsc_net_server_t*)env;
    if (!server || server->close_emitted) return;
    server->abort_requested = true;
}

static void tsc_net_socket_close_internal(tsc_net_socket_t* socket) {
    if (!socket || socket->close_emitted) return;
    if (socket->fd >= 0) {
        close(socket->fd);
        socket->fd = -1;
    }
    if (socket->tls_ssl) {
        SSL_free(socket->tls_ssl);
        socket->tls_ssl = NULL;
    }
    if (socket->tls_ctx) {
        SSL_CTX_free(socket->tls_ctx);
        socket->tls_ctx = NULL;
    }
    socket->write_head = NULL;
    socket->write_tail = NULL;
    socket->writable_length = 0;
    socket->writable_need_drain = false;
    socket->end_requested = false;
    socket->end_callback = tsc_value_undefined();
    if (socket->server) {
        tsc_net_server_t* server = socket->server;
        socket->server = NULL;
        if (server->connection_count > 0) server->connection_count--;
        tsc_net_server_refresh_props(server);
    }
    socket->destroyed = true;
    socket->connecting = false;
    socket->readable_ended = true;
    socket->writable_ended = true;
    tsc_net_socket_refresh_state_props(socket);
    tsc_net_socket_refresh_write_props(socket);
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("destroyed", 9), tsc_value_bool(true));
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("connecting", 10), tsc_value_bool(false));
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("readyState", 10), tsc_value_string(tsc_str_from_lit("closed", 6)));
    if (socket->poll_timer != 0.0) {
        tsc_clear_timeout(socket->poll_timer);
        socket->poll_timer = 0.0;
    }
    if (socket->idle_timeout_timer != 0.0) {
        tsc_clear_timeout(socket->idle_timeout_timer);
        socket->idle_timeout_timer = 0.0;
    }
    socket->idle_timeout_ms = 0.0;
    socket->close_emitted = true;
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(socket->event.emitter, tsc_str_from_lit("close", 5), empty);
}

static void tsc_net_socket_timeout(void* env) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (!socket || socket->destroyed || socket->close_emitted) return;
    socket->idle_timeout_timer = 0.0;
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(socket->event.emitter, tsc_str_from_lit("timeout", 7), empty);
}

static void tsc_net_socket_reset_idle_timer(tsc_net_socket_t* socket) {
    if (!socket || socket->destroyed || socket->idle_timeout_ms <= 0.0) return;
    if (socket->idle_timeout_timer != 0.0) {
        tsc_clear_timeout(socket->idle_timeout_timer);
    }
    socket->idle_timeout_timer = tsc_set_timeout(tsc_net_socket_timeout, socket, socket->idle_timeout_ms);
    if (!socket->refed) tsc_unref_timeout(socket->idle_timeout_timer);
}

static int tsc_net_socket_send_now(tsc_net_socket_t* socket, const uint8_t* bytes, size_t len, size_t* written_out) {
    if (written_out) *written_out = 0;
    if (!socket || socket->fd < 0 || socket->destroyed || socket->connecting || socket->writable_ended) return -1;
    size_t written = 0;
    while (written < len) {
        ssize_t n;
        if (socket->tls) {
            int ssl_n = SSL_write(socket->tls_ssl, bytes + written, (int)(len - written));
            if (ssl_n <= 0) {
                int ssl_error = SSL_get_error(socket->tls_ssl, ssl_n);
                if (ssl_error == SSL_ERROR_WANT_READ || ssl_error == SSL_ERROR_WANT_WRITE) {
                    if (written_out) *written_out = written;
                    return 0;
                }
                tsc_net_socket_emit_error(socket, EIO);
                tsc_net_socket_close_internal(socket);
                if (written_out) *written_out = written;
                return -1;
            }
            n = ssl_n;
        } else {
            n = send(socket->fd, bytes + written, len - written, MSG_NOSIGNAL);
        }
        if (n > 0) {
            written += (size_t)n;
            socket->bytes_written += (uint64_t)n;
            tsc_net_socket_refresh_byte_props(socket);
            tsc_net_socket_reset_idle_timer(socket);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (written_out) *written_out = written;
            return 0;
        }
        tsc_net_socket_emit_error(socket, errno);
        tsc_net_socket_close_internal(socket);
        if (written_out) *written_out = written;
        return -1;
    }
    if (written_out) *written_out = written;
    return 1;
}

static void tsc_net_socket_queue_write(tsc_net_socket_t* socket, const uint8_t* data, size_t len, tsc_value_t callback) {
    if (!socket || len == 0) {
        tsc_net_socket_invoke_callback(callback);
        return;
    }
    tsc_net_write_request_t* request = (tsc_net_write_request_t*)TSC_GC_MALLOC(sizeof(tsc_net_write_request_t));
    request->next = NULL;
    request->data = (uint8_t*)TSC_GC_MALLOC_ATOMIC(len);
    memcpy(request->data, data, len);
    request->len = len;
    request->offset = 0;
    request->callback = callback;
    if (socket->write_tail) {
        socket->write_tail->next = request;
    } else {
        socket->write_head = request;
    }
    socket->write_tail = request;
    socket->writable_length += len;
    if (socket->writable_length >= TSC_NET_SOCKET_HIGH_WATER_MARK) {
        socket->writable_need_drain = true;
    }
    tsc_net_socket_refresh_write_props(socket);
}

static bool tsc_net_socket_write_bytes(tsc_net_socket_t* socket, const void* data, size_t len, tsc_value_t callback) {
    if (!socket || socket->fd < 0 || socket->destroyed || socket->connecting || socket->writable_ended || socket->end_requested) return false;
    const uint8_t* bytes = (const uint8_t*)data;
    if (len == 0) {
        tsc_net_socket_invoke_callback(callback);
        return true;
    }
    if (socket->write_head || len > TSC_NET_SOCKET_HIGH_WATER_MARK) {
        tsc_net_socket_queue_write(socket, bytes, len, callback);
    } else {
        size_t written = 0;
        int status = tsc_net_socket_send_now(socket, bytes, len, &written);
        if (status < 0) return false;
        if (written == len) {
            tsc_net_socket_invoke_callback(callback);
            return true;
        }
        tsc_net_socket_queue_write(socket, bytes + written, len - written, callback);
    }
    return !socket->writable_need_drain && socket->writable_length < TSC_NET_SOCKET_HIGH_WATER_MARK;
}

static void tsc_net_socket_flush_writes(tsc_net_socket_t* socket) {
    if (!socket || socket->destroyed || socket->fd < 0) return;
    while (socket->write_head) {
        tsc_net_write_request_t* request = socket->write_head;
        size_t written = 0;
        int status = tsc_net_socket_send_now(socket, request->data + request->offset, request->len - request->offset, &written);
        request->offset += written;
        if (socket->writable_length >= written) {
            socket->writable_length -= written;
        } else {
            socket->writable_length = 0;
        }
        tsc_net_socket_refresh_write_props(socket);
        if (status < 0 || socket->destroyed) return;
        if (request->offset < request->len) return;
        socket->write_head = request->next;
        if (!socket->write_head) socket->write_tail = NULL;
        request->next = NULL;
        tsc_value_t callback = request->callback;
        request->callback = tsc_value_undefined();
        tsc_net_socket_invoke_callback(callback);
        if (socket->destroyed) return;
    }
    if (socket->end_requested) tsc_net_socket_complete_end(socket);
    if (socket->destroyed) return;
    tsc_net_socket_emit_drain(socket);
    tsc_net_socket_refresh_write_props(socket);
}

static tsc_value_t tsc_net_socket_set_encoding(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (args && args->len > 0) {
        tsc_str_t* encoding = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
        if (!encoding || (!str_lit_eq(encoding, "utf8") && !str_lit_eq(encoding, "utf-8"))) {
            tsc_throw_str(tsc_str_from_cstr("net.Socket.setEncoding only supports utf8 encoding"));
        }
        if (socket) socket->encoding_utf8 = true;
    }
    return this_arg;
}

static tsc_value_t tsc_net_socket_set_no_delay(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    bool enabled = true;
    if (args && args->len > 0 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0))) {
        enabled = tsc_value_as_bool(TSC_ARR(tsc_value_t, args, 0));
    }
    if (socket && socket->fd >= 0) {
        int value = enabled ? 1 : 0;
        if (setsockopt(socket->fd, IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value)) != 0) {
            tsc_throw_str(tsc_str_from_cstr("net.Socket.setNoDelay failed"));
        }
    }
    return this_arg;
}

static tsc_value_t tsc_net_socket_set_keep_alive(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    bool enabled = true;
    double initial_delay = 0.0;
    if (args && args->len > 0 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0))) {
        enabled = tsc_value_as_bool(TSC_ARR(tsc_value_t, args, 0));
    }
    if (args && args->len > 1 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 1)) && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 1))) {
        tsc_value_t delay = TSC_ARR(tsc_value_t, args, 1);
        if (!tsc_value_number_is_safe_integer(delay) || tsc_value_as_num(delay) < 0.0) {
            tsc_throw_str(tsc_str_from_cstr("net.Socket.setKeepAlive initialDelay must be a non-negative safe integer"));
        }
        initial_delay = tsc_value_as_num(delay);
    }
    if (socket && socket->fd >= 0) {
        int keep_alive = enabled ? 1 : 0;
        if (setsockopt(socket->fd, SOL_SOCKET, SO_KEEPALIVE, &keep_alive, sizeof(keep_alive)) != 0) {
            tsc_throw_str(tsc_str_from_cstr("net.Socket.setKeepAlive failed"));
        }
        if (enabled && initial_delay > 0.0) {
            double seconds_value = initial_delay / 1000.0;
            int seconds = seconds_value >= (double)INT_MAX ? INT_MAX : (int)seconds_value;
            if (seconds < INT_MAX && (seconds < 1 || initial_delay > (double)seconds * 1000.0)) seconds++;
            if (seconds < 1) seconds = 1;
#if defined(TCP_KEEPIDLE)
            (void)setsockopt(socket->fd, IPPROTO_TCP, TCP_KEEPIDLE, &seconds, sizeof(seconds));
#elif defined(TCP_KEEPALIVE)
            (void)setsockopt(socket->fd, IPPROTO_TCP, TCP_KEEPALIVE, &seconds, sizeof(seconds));
#endif
        }
    }
    return this_arg;
}

static tsc_value_t tsc_net_socket_set_timeout(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (!args || args->len < 1 || !tsc_value_number_is_finite(TSC_ARR(tsc_value_t, args, 0)) ||
        tsc_value_as_num(TSC_ARR(tsc_value_t, args, 0)) < 0.0) {
        tsc_throw_str(tsc_str_from_cstr("net.Socket.setTimeout timeout must be a non-negative finite number"));
    }
    double timeout_ms = tsc_value_as_num(TSC_ARR(tsc_value_t, args, 0));
    if (args->len > 1 && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 1)) &&
        !tsc_value_is_callable(TSC_ARR(tsc_value_t, args, 1))) {
        tsc_throw_str(tsc_str_from_cstr("net.Socket.setTimeout callback must be callable"));
    }
    if (socket) {
        socket->idle_timeout_ms = timeout_ms;
        if (socket->idle_timeout_timer != 0.0) {
            tsc_clear_timeout(socket->idle_timeout_timer);
            socket->idle_timeout_timer = 0.0;
        }
        if (args->len > 1 && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 1))) {
            tsc_net_register_listener(&socket->event, "timeout", TSC_ARR(tsc_value_t, args, 1), false);
        }
        if (timeout_ms > 0.0 && !socket->destroyed) {
            socket->idle_timeout_timer = tsc_set_timeout(tsc_net_socket_timeout, socket, timeout_ms);
            if (!socket->refed) tsc_unref_timeout(socket->idle_timeout_timer);
        }
    }
    return this_arg;
}

static tsc_value_t tsc_net_socket_pause(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (socket) socket->read_paused = true;
    return this_arg;
}

static tsc_value_t tsc_net_socket_resume(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (socket) socket->read_paused = false;
    return this_arg;
}

static bool tsc_net_socket_write_value(tsc_net_socket_t* socket, tsc_value_t value, tsc_value_t callback) {
    tsc_str_t* text = tsc_value_as_string(value);
    if (text) return tsc_net_socket_write_bytes(socket, text->data, text->len, callback);
    tsc_buffer_t* buffer = tsc_value_as_buffer(value);
    if (buffer) return tsc_net_socket_write_bytes(socket, buffer->data, buffer->len, callback);
    tsc_throw_str(tsc_str_from_cstr("net.Socket.write expects string or Buffer"));
    return false;
}

static tsc_value_t tsc_net_socket_write(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (!socket || !args || args->len < 1) return tsc_value_bool(false);
    tsc_value_t callback = args->len > 1 ? TSC_ARR(tsc_value_t, args, 1) : tsc_value_undefined();
    return tsc_value_bool(tsc_net_socket_write_value(socket, TSC_ARR(tsc_value_t, args, 0), callback));
}

static tsc_value_t tsc_net_socket_end(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    tsc_value_t callback = tsc_value_undefined();
    if (args && args->len > 0) {
        tsc_value_t first = TSC_ARR(tsc_value_t, args, 0);
        if (tsc_value_is_callable(first)) {
            callback = first;
        } else if (!tsc_value_is_undefined(first)) {
            (void)tsc_net_socket_write_value(socket, first, tsc_value_undefined());
            if (args->len > 1) callback = TSC_ARR(tsc_value_t, args, 1);
        }
    }
    if (socket && socket->fd >= 0 && !socket->writable_ended) {
        socket->end_requested = true;
        socket->end_callback = callback;
        if (!socket->write_head) tsc_net_socket_complete_end(socket);
    } else {
        tsc_net_socket_invoke_callback(callback);
    }
    return this_arg;
}

static tsc_value_t tsc_net_socket_destroy(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    tsc_value_t error = tsc_value_undefined();
    tsc_value_t callback = tsc_value_undefined();
    if (args && args->len > 0) {
        tsc_value_t first = TSC_ARR(tsc_value_t, args, 0);
        if (tsc_value_is_callable(first)) {
            callback = first;
        } else {
            if (!tsc_value_is_nullish(first)) error = first;
            if (args->len > 1 && tsc_value_is_callable(TSC_ARR(tsc_value_t, args, 1))) {
                callback = TSC_ARR(tsc_value_t, args, 1);
            }
        }
    }
    if (socket && socket->close_emitted) {
        tsc_net_socket_invoke_callback(callback);
        return this_arg;
    }
    if (socket) {
        tsc_net_register_listener(&socket->event, "close", callback, true);
        if (!tsc_value_is_undefined(error)) {
            tsc_child_emit_one_value(socket->event.emitter, "error", error);
        }
    }
    tsc_net_socket_close_internal(socket);
    return this_arg;
}

static tsc_value_t tsc_net_socket_address(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (!socket || socket->fd < 0) return tsc_value_null();
    struct sockaddr_storage local;
    socklen_t len = sizeof(local);
    memset(&local, 0, sizeof(local));
    if (getsockname(socket->fd, (struct sockaddr*)&local, &len) != 0) return tsc_value_null();
    return tsc_net_endpoint_value(&local);
}

static tsc_value_t tsc_net_socket_ref(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (socket) {
        socket->refed = true;
        tsc_ref_timeout(socket->poll_timer);
        tsc_ref_timeout(socket->idle_timeout_timer);
    }
    return this_arg;
}

static tsc_value_t tsc_net_socket_unref(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (socket) {
        socket->refed = false;
        tsc_unref_timeout(socket->poll_timer);
        tsc_unref_timeout(socket->idle_timeout_timer);
    }
    return this_arg;
}

static tsc_value_t tsc_net_server_ref(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_net_server_t* server = (tsc_net_server_t*)env;
    if (server) {
        server->refed = true;
        tsc_ref_timeout(server->poll_timer);
    }
    return this_arg;
}

static tsc_value_t tsc_net_server_unref(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_net_server_t* server = (tsc_net_server_t*)env;
    if (server) {
        server->refed = false;
        tsc_unref_timeout(server->poll_timer);
    }
    return this_arg;
}

static void tsc_net_socket_add_methods(tsc_object_t* object, tsc_net_socket_t* socket) {
    tsc_child_add_event_methods(object, &socket->event);
    tsc_object_set(object, tsc_str_from_lit("setEncoding", 11), tsc_value_function_generic_named(tsc_net_socket_set_encoding, socket, 1.0, tsc_str_from_lit("setEncoding", 11)));
    tsc_object_set(object, tsc_str_from_lit("setNoDelay", 10), tsc_value_function_generic_named(tsc_net_socket_set_no_delay, socket, 0.0, tsc_str_from_lit("setNoDelay", 10)));
    tsc_object_set(object, tsc_str_from_lit("setKeepAlive", 12), tsc_value_function_generic_named(tsc_net_socket_set_keep_alive, socket, 0.0, tsc_str_from_lit("setKeepAlive", 12)));
    tsc_object_set(object, tsc_str_from_lit("setTimeout", 10), tsc_value_function_generic_named(tsc_net_socket_set_timeout, socket, 1.0, tsc_str_from_lit("setTimeout", 10)));
    tsc_object_set(object, tsc_str_from_lit("pause", 5), tsc_value_function_generic_named(tsc_net_socket_pause, socket, 0.0, tsc_str_from_lit("pause", 5)));
    tsc_object_set(object, tsc_str_from_lit("resume", 6), tsc_value_function_generic_named(tsc_net_socket_resume, socket, 0.0, tsc_str_from_lit("resume", 6)));
    tsc_object_set(object, tsc_str_from_lit("write", 5), tsc_value_function_generic_named(tsc_net_socket_write, socket, 1.0, tsc_str_from_lit("write", 5)));
    tsc_object_set(object, tsc_str_from_lit("end", 3), tsc_value_function_generic_named(tsc_net_socket_end, socket, 0.0, tsc_str_from_lit("end", 3)));
    tsc_object_set(object, tsc_str_from_lit("destroy", 7), tsc_value_function_generic_named(tsc_net_socket_destroy, socket, 0.0, tsc_str_from_lit("destroy", 7)));
    tsc_object_set(object, tsc_str_from_lit("address", 7), tsc_value_function_generic_named(tsc_net_socket_address, socket, 0.0, tsc_str_from_lit("address", 7)));
    tsc_object_set(object, tsc_str_from_lit("ref", 3), tsc_value_function_generic_named(tsc_net_socket_ref, socket, 0.0, tsc_str_from_lit("ref", 3)));
    tsc_object_set(object, tsc_str_from_lit("unref", 5), tsc_value_function_generic_named(tsc_net_socket_unref, socket, 0.0, tsc_str_from_lit("unref", 5)));
}

static tsc_value_t tsc_net_socket_new(int fd, bool connecting, bool client_socket, tsc_net_socket_t** out_socket) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)TSC_GC_MALLOC(sizeof(tsc_net_socket_t));
    memset(socket, 0, sizeof(*socket));
    socket->fd = fd;
    socket->connecting = connecting;
    socket->client_socket = client_socket;
    socket->connect_emitted = !client_socket;
    socket->read_paused = false;
    socket->idle_timeout_timer = 0.0;
    socket->idle_timeout_ms = 0.0;
    socket->poll_timer = 0.0;
    socket->refed = true;
    socket->end_callback = tsc_value_undefined();
    socket->abort_signal = tsc_value_undefined();
    socket->event.emitter = tsc_event_emitter_new();
    tsc_object_t* object = tsc_object_new();
    socket->event.object = object;
    socket->event.value = tsc_value_object(object);
    tsc_net_socket_add_methods(object, socket);
    tsc_object_set(object, tsc_str_from_lit("connecting", 10), tsc_value_bool(connecting));
    tsc_object_set(object, tsc_str_from_lit("destroyed", 9), tsc_value_bool(false));
    tsc_object_set(object, tsc_str_from_lit("readyState", 10), tsc_value_string(tsc_str_from_lit(connecting ? "opening" : "open", connecting ? 7 : 4)));
    tsc_object_set(object, tsc_str_from_lit("bytesRead", 9), tsc_value_num(0.0));
    tsc_object_set(object, tsc_str_from_lit("bytesWritten", 12), tsc_value_num(0.0));
    tsc_object_set(object, tsc_str_from_lit("writableHighWaterMark", 21), tsc_value_num((double)TSC_NET_SOCKET_HIGH_WATER_MARK));
    tsc_object_set(object, tsc_str_from_lit("writableLength", 14), tsc_value_num(0.0));
    tsc_object_set(object, tsc_str_from_lit("writableNeedDrain", 17), tsc_value_bool(false));
    tsc_object_set(object, tsc_str_from_lit("localAddress", 12), tsc_value_null());
    tsc_object_set(object, tsc_str_from_lit("localPort", 9), tsc_value_null());
    tsc_object_set(object, tsc_str_from_lit("remoteAddress", 13), tsc_value_null());
    tsc_object_set(object, tsc_str_from_lit("remotePort", 10), tsc_value_null());
    tsc_object_set(object, tsc_str_from_lit("localFamily", 11), tsc_value_null());
    tsc_object_set(object, tsc_str_from_lit("remoteFamily", 12), tsc_value_null());
    tsc_object_set(object, tsc_str_from_lit("readable", 8), tsc_value_bool(true));
    tsc_object_set(object, tsc_str_from_lit("writable", 8), tsc_value_bool(true));
    tsc_object_set(object, tsc_str_from_lit("readableEnded", 13), tsc_value_bool(false));
    tsc_object_set(object, tsc_str_from_lit("writableEnded", 13), tsc_value_bool(false));
    if (!connecting) tsc_net_socket_refresh_endpoint_props(socket);
    socket->poll_timer = tsc_set_interval(tsc_net_socket_poll, socket, 1.0);
    if (out_socket) *out_socket = socket;
    return socket->event.value;
}

static bool tsc_net_socket_enable_tls_server(tsc_net_socket_t* socket, SSL_CTX* ctx) {
    if (!socket || !ctx || socket->fd < 0) return false;
    SSL* ssl = SSL_new(ctx);
    if (!ssl || SSL_set_fd(ssl, socket->fd) != 1) {
        if (ssl) SSL_free(ssl);
        return false;
    }
    if (SSL_CTX_up_ref(ctx) != 1) {
        SSL_free(ssl);
        return false;
    }
    SSL_set_accept_state(ssl);
    socket->tls = true;
    socket->tls_server = true;
    socket->tls_handshake_complete = false;
    socket->tls_want_write = true;
    socket->tls_ctx = ctx;
    socket->tls_ssl = ssl;
    return true;
}

static void tsc_net_socket_emit_connect(tsc_net_socket_t* socket) {
    if (!socket || socket->connect_emitted) return;
    socket->connect_emitted = true;
    socket->connecting = false;
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("connecting", 10), tsc_value_bool(false));
    tsc_value_set_prop(socket->event.value, tsc_str_from_lit("readyState", 10), tsc_value_string(tsc_str_from_lit("open", 4)));
    tsc_net_socket_refresh_endpoint_props(socket);
    tsc_net_socket_reset_idle_timer(socket);
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(socket->event.emitter, tsc_str_from_lit("connect", 7), empty);
}

static bool tsc_net_socket_tls_handshake(tsc_net_socket_t* socket) {
    if (!socket || !socket->tls || socket->tls_handshake_complete || !socket->tls_ssl) return true;
    int result = socket->tls_server ? SSL_accept(socket->tls_ssl) : SSL_connect(socket->tls_ssl);
    if (result == 1) {
        socket->tls_handshake_complete = true;
        socket->tls_want_write = false;
        return true;
    }
    int ssl_error = SSL_get_error(socket->tls_ssl, result);
    if (ssl_error == SSL_ERROR_WANT_READ || ssl_error == SSL_ERROR_WANT_WRITE) {
        socket->tls_want_write = ssl_error == SSL_ERROR_WANT_WRITE;
        return true;
    }
    tsc_net_socket_emit_error(socket, EIO);
    tsc_net_socket_close_internal(socket);
    return false;
}

static void tsc_net_socket_read(tsc_net_socket_t* socket) {
    if (!socket || socket->fd < 0 || socket->readable_ended) return;
    for (;;) {
        uint8_t chunk[4096];
        ssize_t n;
        if (socket->tls) {
            int ssl_n = SSL_read(socket->tls_ssl, chunk, sizeof(chunk));
            if (ssl_n <= 0) {
                int ssl_error = SSL_get_error(socket->tls_ssl, ssl_n);
                if (ssl_error == SSL_ERROR_WANT_READ || ssl_error == SSL_ERROR_WANT_WRITE) return;
                if (ssl_error == SSL_ERROR_ZERO_RETURN) {
                    n = 0;
                } else if (ssl_error == SSL_ERROR_SYSCALL && ssl_n == 0 && errno == 0) {
                    n = 0;
                } else {
                    tsc_net_socket_emit_error(socket, EIO);
                    tsc_net_socket_close_internal(socket);
                    return;
                }
            } else {
                n = ssl_n;
            }
        } else {
            n = recv(socket->fd, chunk, sizeof(chunk), 0);
        }
        if (n > 0) {
            socket->bytes_read += (uint64_t)n;
            tsc_net_socket_refresh_byte_props(socket);
            tsc_net_socket_reset_idle_timer(socket);
            tsc_value_t value;
            if (socket->encoding_utf8) {
                value = tsc_value_string(child_capture_string(chunk, (size_t)n));
            } else {
                tsc_buffer_t* buffer = tsc_buffer_alloc((double)n, 0);
                memcpy(buffer->data, chunk, (size_t)n);
                value = tsc_value_buffer(buffer);
            }
            tsc_child_emit_one_value(socket->event.emitter, "data", value);
            continue;
        }
        if (n == 0) {
            socket->readable_ended = true;
            tsc_net_socket_refresh_state_props(socket);
            tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
            (void)tsc_event_emitter_emit(socket->event.emitter, tsc_str_from_lit("end", 3), empty);
            if (socket->writable_ended || !socket->client_socket) tsc_net_socket_close_internal(socket);
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        tsc_net_socket_emit_error(socket, errno);
        tsc_net_socket_close_internal(socket);
        return;
    }
}

static void tsc_net_socket_poll(void* env) {
    tsc_net_socket_t* socket = (tsc_net_socket_t*)env;
    if (!socket || socket->destroyed || socket->fd < 0) return;
    if (socket->abort_requested) {
        socket->abort_requested = false;
        tsc_child_emit_one_value(socket->event.emitter, "error", tsc_net_socket_abort_reason(socket));
        tsc_net_socket_close_internal(socket);
        return;
    }
    struct pollfd descriptor;
    descriptor.fd = socket->fd;
    descriptor.events = POLLHUP | POLLERR;
    if (!socket->read_paused || socket->connecting || (socket->tls && !socket->tls_handshake_complete) || (socket->tls && socket->write_head)) descriptor.events |= POLLIN;
    descriptor.revents = 0;
    if (socket->connecting || (socket->tls && !socket->tls_handshake_complete && socket->tls_want_write) || socket->write_head) descriptor.events |= POLLOUT;
    int ready = poll(&descriptor, 1, 0);
    if (ready < 0) {
        if (errno == EINTR) return;
        tsc_net_socket_emit_error(socket, errno);
        tsc_net_socket_close_internal(socket);
        return;
    }
    if (socket->connecting && ready > 0 && (descriptor.revents & (POLLOUT | POLLERR | POLLHUP))) {
        int error = 0;
        socklen_t error_len = sizeof(error);
        if (getsockopt(socket->fd, SOL_SOCKET, SO_ERROR, &error, &error_len) != 0 || error != 0) {
            tsc_net_socket_emit_error(socket, error != 0 ? error : errno);
            tsc_net_socket_close_internal(socket);
            return;
        }
        if (!socket->tls) {
            tsc_net_socket_emit_connect(socket);
        } else {
            socket->connecting = false;
            tsc_value_set_prop(socket->event.value, tsc_str_from_lit("connecting", 10), tsc_value_bool(false));
        }
    }
    if (!socket->connecting && socket->tls && !socket->tls_handshake_complete && ready > 0 &&
        (descriptor.revents & (POLLIN | POLLOUT | POLLERR | POLLHUP))) {
        if (!tsc_net_socket_tls_handshake(socket)) return;
    }
    if (!socket->connecting && (!socket->tls || socket->tls_handshake_complete) && !socket->connect_emitted) {
        tsc_net_socket_emit_connect(socket);
    }
    if (!socket->connecting && (!socket->tls || socket->tls_handshake_complete) && socket->write_head && ready > 0 &&
        (descriptor.revents & (POLLIN | POLLOUT | POLLHUP | POLLERR))) {
        tsc_net_socket_flush_writes(socket);
        if (socket->destroyed) return;
    }
    if (!socket->read_paused && !socket->connecting && (!socket->tls || socket->tls_handshake_complete) && ready > 0 && (descriptor.revents & (POLLIN | POLLHUP | POLLERR))) {
        tsc_net_socket_read(socket);
    }
}

static tsc_value_t tsc_net_server_address(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_net_server_t* server = (tsc_net_server_t*)env;
    if (!server || server->fd < 0 || !server->listening) return tsc_value_null();
    struct sockaddr_storage address;
    socklen_t len = sizeof(address);
    memset(&address, 0, sizeof(address));
    if (getsockname(server->fd, (struct sockaddr*)&address, &len) != 0) return tsc_value_null();
    return tsc_net_endpoint_value(&address);
}

static void tsc_net_server_close_internal(tsc_net_server_t* server) {
    if (!server || server->close_emitted) return;
    if (server->fd >= 0) {
        close(server->fd);
        server->fd = -1;
    }
    if (server->tls_ctx) {
        SSL_CTX_free(server->tls_ctx);
        server->tls_ctx = NULL;
    }
    server->listening = false;
    tsc_net_server_refresh_props(server);
    server->close_emitted = true;
    if (server->poll_timer != 0.0) {
        tsc_clear_timeout(server->poll_timer);
        server->poll_timer = 0.0;
    }
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(server->event.emitter, tsc_str_from_lit("close", 5), empty);
}

static bool tsc_net_server_process_abort(tsc_net_server_t* server) {
    if (!server || !server->abort_requested) return false;
    server->abort_requested = false;
    tsc_child_emit_one_value(server->event.emitter, "error", tsc_net_server_abort_reason(server));
    tsc_net_server_close_internal(server);
    return true;
}

static tsc_value_t tsc_net_server_close(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_net_server_t* server = (tsc_net_server_t*)env;
    if (args && args->len > 0 && tsc_value_is_callable(TSC_ARR(tsc_value_t, args, 0))) {
        tsc_net_register_listener(&server->event, "close", TSC_ARR(tsc_value_t, args, 0), true);
    }
    tsc_net_server_close_internal(server);
    return this_arg;
}

static tsc_value_t tsc_net_server_get_connections(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_net_server_t* server = (tsc_net_server_t*)env;
    if (!args || args->len < 1 || !tsc_value_is_callable(TSC_ARR(tsc_value_t, args, 0))) {
        tsc_throw_str(tsc_str_from_cstr("net.Server.getConnections expects a callback"));
    }
    tsc_net_server_connections_request_t* request =
        (tsc_net_server_connections_request_t*)TSC_GC_MALLOC(sizeof(tsc_net_server_connections_request_t));
    request->server = server;
    request->callback = TSC_ARR(tsc_value_t, args, 0);
    (void)tsc_set_immediate(tsc_net_server_get_connections_deferred, request);
    return tsc_value_undefined();
}

static tsc_value_t tsc_net_server_listen(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_net_server_t* server = (tsc_net_server_t*)env;
    if (!server || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("net.Server.listen expects a port"));
    }
    tsc_value_t port_value = TSC_ARR(tsc_value_t, args, 0);
    tsc_str_t* host = NULL;
    tsc_value_t callback = tsc_value_undefined();
    int backlog = 16;
    bool ipv6_only = false;
    bool ipv6_only_set = false;
    tsc_value_t abort_signal = tsc_value_undefined();
    bool options_form = value_is_box(port_value) && value_tag(port_value) == TSC_VALUE_TAG_OBJECT;
    if (options_form) {
        tsc_value_t options_port = tsc_value_get_prop(port_value, tsc_str_from_lit("port", 4));
        if (tsc_value_is_nullish(options_port)) {
            tsc_throw_str(tsc_str_from_cstr("net.Server.listen options.port is required"));
        }
        tsc_value_t options_host = tsc_value_get_prop(port_value, tsc_str_from_lit("host", 4));
        if (!tsc_value_is_nullish(options_host)) {
            host = tsc_value_as_string(options_host);
            if (!host) {
                tsc_throw_str(tsc_str_from_cstr("net.Server.listen options.host must be a string"));
            }
        }
        tsc_value_t options_backlog = tsc_value_get_prop(port_value, tsc_str_from_lit("backlog", 7));
        if (!tsc_value_is_nullish(options_backlog)) {
            if (!tsc_value_number_is_finite(options_backlog) || !tsc_value_number_is_integer(options_backlog) ||
                tsc_value_as_num(options_backlog) < 0.0 || tsc_value_as_num(options_backlog) > (double)INT_MAX) {
                tsc_throw_str(tsc_str_from_cstr("net.Server.listen options.backlog must be a non-negative finite integer"));
            }
            backlog = (int)tsc_value_as_num(options_backlog);
        }
        tsc_value_t options_ipv6_only = tsc_value_get_prop(port_value, tsc_str_from_lit("ipv6Only", 8));
        if (!tsc_value_is_nullish(options_ipv6_only)) {
            if (!value_is_box(options_ipv6_only) ||
                (value_tag(options_ipv6_only) != TSC_VALUE_TAG_FALSE && value_tag(options_ipv6_only) != TSC_VALUE_TAG_TRUE)) {
                tsc_throw_str(tsc_str_from_cstr("net.Server.listen options.ipv6Only must be a boolean"));
            }
            ipv6_only = tsc_value_as_bool(options_ipv6_only);
            ipv6_only_set = true;
        }
        abort_signal = tsc_value_get_prop(port_value, tsc_str_from_lit("signal", 6));
        port_value = options_port;
        if (args->len > 1) {
            callback = TSC_ARR(tsc_value_t, args, 1);
            if (!tsc_value_is_nullish(callback) && !tsc_value_is_callable(callback)) {
                tsc_throw_str(tsc_str_from_cstr("net.Server.listen options callback must be a function"));
            }
        }
    }
    double port = tsc_value_as_num(port_value);
    if (!tsc_value_number_is_finite(port) || !tsc_value_number_is_integer(port) || port < 0.0 || port > 65535.0) {
        tsc_throw_str(tsc_str_from_cstr("net.Server.listen port must be an integer from 0 to 65535"));
    }
    if (!options_form && args->len > 1) {
        tsc_value_t second = TSC_ARR(tsc_value_t, args, 1);
        if (tsc_value_is_callable(second)) callback = second;
        else if (!tsc_value_is_undefined(second) && !tsc_value_is_nullish(second)) host = tsc_value_as_string(second);
    }
    if (!options_form && args->len > 2 && tsc_value_is_callable(TSC_ARR(tsc_value_t, args, 2))) callback = TSC_ARR(tsc_value_t, args, 2);
    if (!options_form && !host && args->len > 1 && !tsc_value_is_callable(TSC_ARR(tsc_value_t, args, 1)) && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 1))) {
        tsc_throw_str(tsc_str_from_cstr("net.Server.listen host must be a string"));
    }
    if (!tsc_value_is_undefined(callback) && tsc_value_is_callable(callback)) {
        tsc_net_register_listener(&server->event, "listening", callback, true);
    }
    if (server->fd >= 0) return this_arg;
    struct sockaddr_storage endpoint;
    socklen_t endpoint_len = 0;
    tsc_os_text_check(host, "argument 'hostname'", TSC_OS_TEXT_STRING);
    if (!tsc_net_resolve_endpoint(host, AF_UNSPEC, &endpoint, &endpoint_len)) {
        tsc_throw_str(tsc_str_from_cstr("net.Server.listen host could not be resolved"));
    }
    int fd = socket(endpoint.ss_family, SOCK_STREAM, 0);
    if (fd < 0 || !tsc_net_set_nonblocking(fd)) {
        int error = errno;
        if (fd >= 0) close(fd);
        char message[128];
        snprintf(message, sizeof(message), "net.Server.listen socket initialization failed: %s", strerror(error));
        tsc_throw_str(tsc_str_from_cstr(message));
    }
    int reuse = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (endpoint.ss_family == AF_INET6 && ipv6_only_set) {
#ifdef IPV6_V6ONLY
        int only = ipv6_only ? 1 : 0;
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only)) != 0) {
            int error = errno;
            close(fd);
            tsc_throw_str(tsc_str_from_cstr(strerror(error)));
        }
#else
        if (ipv6_only) {
            close(fd);
            tsc_throw_str(tsc_str_from_cstr("net.Server.listen ipv6Only is unavailable on this platform"));
        }
#endif
    }
    if (endpoint.ss_family == AF_INET) {
        ((struct sockaddr_in*)&endpoint)->sin_port = htons((uint16_t)port);
    } else if (endpoint.ss_family == AF_INET6) {
        ((struct sockaddr_in6*)&endpoint)->sin6_port = htons((uint16_t)port);
    }
    if (tsc_net_guarded_bind(fd, (struct sockaddr*)&endpoint, endpoint_len) != 0 || listen(fd, backlog) != 0) {
        int error = errno;
        close(fd);
        tsc_throw_str(tsc_str_from_cstr(strerror(error)));
    }
    server->fd = fd;
    server->listening = true;
    server->close_requested = false;
    server->close_emitted = false;
    server->listening_emitted = false;
    server->abort_signal = abort_signal;
    server->abort_signal_root = (value_is_box(abort_signal) && value_tag(abort_signal) == TSC_VALUE_TAG_OBJECT)
        ? value_ptr(abort_signal)
        : NULL;
    tsc_net_server_refresh_props(server);
    server->poll_timer = tsc_set_interval(tsc_net_server_poll, server, 1.0);
    if (!server->refed) tsc_unref_timeout(server->poll_timer);
    if (!tsc_value_is_nullish(abort_signal)) {
        tsc_abort_signal_add_callback(abort_signal, tsc_net_server_abort, server);
    }
    return this_arg;
}

static void tsc_net_server_add_methods(tsc_object_t* object, tsc_net_server_t* server) {
    tsc_child_add_event_methods(object, &server->event);
    tsc_object_set(object, tsc_str_from_lit("listen", 6), tsc_value_function_generic_named(tsc_net_server_listen, server, 1.0, tsc_str_from_lit("listen", 6)));
    tsc_object_set(object, tsc_str_from_lit("close", 5), tsc_value_function_generic_named(tsc_net_server_close, server, 0.0, tsc_str_from_lit("close", 5)));
    tsc_object_set(object, tsc_str_from_lit("getConnections", 14), tsc_value_function_generic_named(tsc_net_server_get_connections, server, 1.0, tsc_str_from_lit("getConnections", 14)));
    tsc_object_set(object, tsc_str_from_lit("address", 7), tsc_value_function_generic_named(tsc_net_server_address, server, 0.0, tsc_str_from_lit("address", 7)));
    tsc_object_set(object, tsc_str_from_lit("ref", 3), tsc_value_function_generic_named(tsc_net_server_ref, server, 0.0, tsc_str_from_lit("ref", 3)));
    tsc_object_set(object, tsc_str_from_lit("unref", 5), tsc_value_function_generic_named(tsc_net_server_unref, server, 0.0, tsc_str_from_lit("unref", 5)));
}

static void tsc_net_server_poll(void* env) {
    tsc_net_server_t* server = (tsc_net_server_t*)env;
    if (!server || server->fd < 0 || !server->listening) return;
    if (tsc_net_server_process_abort(server)) return;
    if (!server->listening_emitted) {
        server->listening_emitted = true;
        tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
        (void)tsc_event_emitter_emit(server->event.emitter, tsc_str_from_lit("listening", 9), empty);
        if (server->fd < 0 || !server->listening) return;
        if (tsc_net_server_process_abort(server)) return;
    }
    for (;;) {
        struct sockaddr_storage address;
        socklen_t address_len = sizeof(address);
        int accepted = accept(server->fd, (struct sockaddr*)&address, &address_len);
        if (accepted < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            tsc_child_emit_one_value(server->event.emitter, "error", tsc_value_string(tsc_str_from_cstr(strerror(errno))));
            return;
        }
        if (!tsc_net_set_nonblocking(accepted)) {
            close(accepted);
            continue;
        }
        tsc_value_t max_connections_value = tsc_value_get_prop(server->event.value, tsc_str_from_lit("maxConnections", 14));
        if (tsc_value_number_is_safe_integer(max_connections_value) &&
            tsc_value_as_num(max_connections_value) > 0.0 &&
            server->connection_count >= (uint64_t)tsc_value_as_num(max_connections_value)) {
            close(accepted);
            continue;
        }
        tsc_net_socket_t* socket = NULL;
        tsc_value_t socket_value = tsc_net_socket_new(accepted, false, false, &socket);
        socket->server = server;
        server->connection_count++;
        tsc_net_server_refresh_props(server);
        if (server->tls_ctx && !tsc_net_socket_enable_tls_server(socket, server->tls_ctx)) {
            tsc_net_socket_close_internal(socket);
            continue;
        }
        tsc_array_t* connection_args = tsc_array_new(sizeof(tsc_value_t), 1);
        tsc_array_push_value(connection_args, socket_value);
        (void)tsc_event_emitter_emit(server->event.emitter, tsc_str_from_lit("connection", 10), connection_args);
    }
}

static tsc_value_t tsc_net_create_server_with_tls(tsc_value_t connection_listener, SSL_CTX* tls_ctx) {
    if (!tsc_value_is_undefined(connection_listener) && !tsc_value_is_nullish(connection_listener) && !tsc_value_is_callable(connection_listener)) {
        tsc_throw_str(tsc_str_from_cstr("net.createServer connection listener must be a function"));
    }
    tsc_net_server_t* server = (tsc_net_server_t*)TSC_GC_MALLOC(sizeof(tsc_net_server_t));
    memset(server, 0, sizeof(*server));
    server->fd = -1;
    server->refed = true;
    server->abort_signal = tsc_value_undefined();
    server->tls_ctx = tls_ctx;
    server->event.emitter = tsc_event_emitter_new();
    tsc_object_t* object = tsc_object_new();
    server->event.object = object;
    server->event.value = tsc_value_object(object);
    tsc_net_server_add_methods(object, server);
    tsc_object_set(object, tsc_str_from_lit("listening", 9), tsc_value_bool(false));
    tsc_object_set(object, tsc_str_from_lit("connections", 11), tsc_value_num(0.0));
    tsc_object_set(object, tsc_str_from_lit("maxConnections", 14), tsc_value_num(0.0));
    if (tsc_value_is_callable(connection_listener)) {
        tsc_net_register_listener(&server->event, "connection", connection_listener, false);
    }
    return server->event.value;
}

tsc_value_t tsc_net_create_server(tsc_value_t connection_listener) {
    return tsc_net_create_server_with_tls(connection_listener, NULL);
}

tsc_value_t tsc_net_create_server_tls(tsc_value_t connection_listener, void* tls_ctx) {
    return tsc_net_create_server_with_tls(connection_listener, (SSL_CTX*)tls_ctx);
}

typedef struct {
    bool no_delay;
    bool no_delay_set;
    bool keep_alive;
    bool keep_alive_set;
    double keep_alive_initial_delay;
    bool keep_alive_initial_delay_set;
} tsc_net_connect_socket_options_t;

static tsc_value_t tsc_net_connect_internal(double port, tsc_str_t* host, int address_family, tsc_str_t* local_address, double local_port, bool local_port_set, double timeout_ms, bool timeout_set, tsc_value_t abort_signal, const tsc_net_connect_socket_options_t* socket_options, tsc_value_t connect_listener, tsc_net_socket_t** out_socket) {
    tsc_os_text_check(host, "property 'options.host'", TSC_OS_TEXT_STRING);
    if (!tsc_os_text_valid(local_address)) {
        tsc_error_t* error = tsc_error_new_named(tsc_str_from_lit("TypeError", 9),
            tsc_str_concat(tsc_str_from_lit("Invalid IP address: ", 20), local_address));
        tsc_error_set_value_field(error, TSC_ERROR_VALUE_FIELD_code, tsc_value_string(tsc_str_from_lit("ERR_INVALID_IP_ADDRESS", 22)));
        tsc_throw_value(tsc_value_error(error));
    }
    if (!tsc_value_number_is_finite(tsc_value_num(port)) || !tsc_value_number_is_integer(tsc_value_num(port)) || port < 1.0 || port > 65535.0) {
        tsc_throw_str(tsc_str_from_cstr("net.connect port must be an integer from 1 to 65535"));
    }
    if (!tsc_value_is_undefined(connect_listener) && !tsc_value_is_nullish(connect_listener) && !tsc_value_is_callable(connect_listener)) {
        tsc_throw_str(tsc_str_from_cstr("net.connect connect listener must be a function"));
    }
    struct sockaddr_storage endpoint;
    socklen_t endpoint_len = 0;
    if (!tsc_net_resolve_endpoint(host, address_family, &endpoint, &endpoint_len)) {
        tsc_throw_str(tsc_str_from_cstr("net.connect host could not be resolved"));
    }
    bool local_bind = local_address != NULL || local_port_set;
    struct sockaddr_storage local_endpoint;
    socklen_t local_endpoint_len = 0;
    if (local_bind) {
        if (local_address) {
            if (!tsc_net_resolve_endpoint(local_address, endpoint.ss_family, &local_endpoint, &local_endpoint_len)) {
                tsc_throw_str(tsc_str_from_cstr("net.connect localAddress could not be resolved"));
            }
            if (local_endpoint.ss_family != endpoint.ss_family) {
                tsc_throw_str(tsc_str_from_cstr("net.connect localAddress family must match host"));
            }
        } else if (endpoint.ss_family == AF_INET) {
            struct sockaddr_in* address = (struct sockaddr_in*)&local_endpoint;
            memset(&local_endpoint, 0, sizeof(local_endpoint));
            address->sin_family = AF_INET;
            address->sin_addr.s_addr = htonl(INADDR_ANY);
            local_endpoint_len = sizeof(*address);
        } else if (endpoint.ss_family == AF_INET6) {
            struct sockaddr_in6* address = (struct sockaddr_in6*)&local_endpoint;
            memset(&local_endpoint, 0, sizeof(local_endpoint));
            address->sin6_family = AF_INET6;
            local_endpoint_len = sizeof(*address);
        } else {
            tsc_throw_str(tsc_str_from_cstr("net.connect local endpoint family is unsupported"));
        }
        if (local_endpoint.ss_family == AF_INET) {
            ((struct sockaddr_in*)&local_endpoint)->sin_port = htons((uint16_t)local_port);
        } else if (local_endpoint.ss_family == AF_INET6) {
            ((struct sockaddr_in6*)&local_endpoint)->sin6_port = htons((uint16_t)local_port);
        }
    }
    int fd = socket(endpoint.ss_family, SOCK_STREAM, 0);
    if (fd < 0 || !tsc_net_set_nonblocking(fd)) {
        int error = errno;
        if (fd >= 0) close(fd);
        char message[128];
        snprintf(message, sizeof(message), "net.connect socket initialization failed: %s", strerror(error));
        tsc_throw_str(tsc_str_from_cstr(message));
    }
    if (local_bind && tsc_net_guarded_bind(fd, (struct sockaddr*)&local_endpoint, local_endpoint_len) != 0) {
        int error = errno;
        close(fd);
        char message[128];
        snprintf(message, sizeof(message), "net.connect local bind failed: %s", strerror(error));
        tsc_throw_str(tsc_str_from_cstr(message));
    }
    if (socket_options && socket_options->no_delay_set) {
        int value = socket_options->no_delay ? 1 : 0;
        if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value)) != 0) {
            close(fd);
            tsc_throw_str(tsc_str_from_cstr("net.connect noDelay failed"));
        }
    }
    if (socket_options && socket_options->keep_alive_set) {
        int keep_alive = socket_options->keep_alive ? 1 : 0;
        if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keep_alive, sizeof(keep_alive)) != 0) {
            close(fd);
            tsc_throw_str(tsc_str_from_cstr("net.connect keepAlive failed"));
        }
        if (socket_options->keep_alive && socket_options->keep_alive_initial_delay_set && socket_options->keep_alive_initial_delay > 0.0) {
            double seconds_value = socket_options->keep_alive_initial_delay / 1000.0;
            int seconds = seconds_value >= (double)INT_MAX ? INT_MAX : (int)seconds_value;
            if (seconds < INT_MAX && (seconds < 1 || socket_options->keep_alive_initial_delay > (double)seconds * 1000.0)) seconds++;
            if (seconds < 1) seconds = 1;
#if defined(TCP_KEEPIDLE)
            (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &seconds, sizeof(seconds));
#elif defined(TCP_KEEPALIVE)
            (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &seconds, sizeof(seconds));
#endif
        }
    }
    if (endpoint.ss_family == AF_INET) {
        ((struct sockaddr_in*)&endpoint)->sin_port = htons((uint16_t)port);
    } else if (endpoint.ss_family == AF_INET6) {
        ((struct sockaddr_in6*)&endpoint)->sin6_port = htons((uint16_t)port);
    }
    int result = tsc_net_guarded_connect(fd, (struct sockaddr*)&endpoint, endpoint_len);
    bool connecting = result != 0;
    if (result != 0 && errno != EINPROGRESS) {
        int error = errno;
        close(fd);
        tsc_throw_str(tsc_str_from_cstr(strerror(error)));
    }
    tsc_net_socket_t* socket = NULL;
    tsc_value_t socket_value = tsc_net_socket_new(fd, connecting, true, &socket);
    if (timeout_set && socket) socket->idle_timeout_ms = timeout_ms;
    if (tsc_value_is_callable(connect_listener)) {
        tsc_net_register_listener(&socket->event, "connect", connect_listener, true);
    }
    if (socket) {
        socket->abort_signal = abort_signal;
        socket->abort_signal_root = (value_is_box(abort_signal) && value_tag(abort_signal) == TSC_VALUE_TAG_OBJECT)
            ? value_ptr(abort_signal)
            : NULL;
        if (!tsc_value_is_nullish(abort_signal)) {
            tsc_abort_signal_add_callback(abort_signal, tsc_net_socket_abort, socket);
        }
    }
    if (out_socket) *out_socket = socket;
    return socket_value;
}

tsc_value_t tsc_net_connect(double port, tsc_str_t* host, tsc_value_t connect_listener) {
    return tsc_net_connect_internal(port, host, AF_UNSPEC, NULL, 0.0, false, 0.0, false, tsc_value_undefined(), NULL, connect_listener, NULL);
}

tsc_value_t tsc_net_connect_options(tsc_value_t options, tsc_value_t connect_listener) {
    if (tsc_value_is_nullish(options)) {
        tsc_throw_str(tsc_str_from_cstr("net.connect options must be an object"));
    }
    tsc_value_t port_value = tsc_value_get_prop(options, tsc_str_from_lit("port", 4));
    if (tsc_value_is_nullish(port_value)) {
        tsc_throw_str(tsc_str_from_cstr("net.connect options.port is required"));
    }
    tsc_value_t host_value = tsc_value_get_prop(options, tsc_str_from_lit("host", 4));
    tsc_str_t* host = NULL;
    if (!tsc_value_is_nullish(host_value)) {
        host = tsc_value_as_string(host_value);
        if (!host) {
            tsc_throw_str(tsc_str_from_cstr("net.connect options.host must be a string"));
        }
    }
    tsc_value_t family_value = tsc_value_get_prop(options, tsc_str_from_lit("family", 6));
    int address_family = AF_UNSPEC;
    if (!tsc_value_is_nullish(family_value)) {
        if (!tsc_value_number_is_finite(family_value) || !tsc_value_number_is_integer(family_value) ||
            (tsc_value_as_num(family_value) != 0.0 && tsc_value_as_num(family_value) != 4.0 && tsc_value_as_num(family_value) != 6.0)) {
            tsc_throw_str(tsc_str_from_cstr("net.connect options.family must be 0, 4, or 6"));
        }
        address_family = tsc_value_as_num(family_value) == 4.0 ? AF_INET :
            (tsc_value_as_num(family_value) == 6.0 ? AF_INET6 : AF_UNSPEC);
    }
    tsc_value_t local_address_value = tsc_value_get_prop(options, tsc_str_from_lit("localAddress", 12));
    tsc_str_t* local_address = NULL;
    if (!tsc_value_is_nullish(local_address_value)) {
        local_address = tsc_value_as_string(local_address_value);
        if (!local_address) {
            tsc_throw_str(tsc_str_from_cstr("net.connect options.localAddress must be a string"));
        }
    }
    tsc_value_t local_port_value = tsc_value_get_prop(options, tsc_str_from_lit("localPort", 9));
    double local_port = 0.0;
    bool local_port_set = false;
    if (!tsc_value_is_nullish(local_port_value)) {
        if (!tsc_value_number_is_finite(local_port_value) || !tsc_value_number_is_integer(local_port_value) ||
            tsc_value_as_num(local_port_value) < 0.0 || tsc_value_as_num(local_port_value) > 65535.0) {
            tsc_throw_str(tsc_str_from_cstr("net.connect options.localPort must be an integer from 0 to 65535"));
        }
        local_port = tsc_value_as_num(local_port_value);
        local_port_set = true;
    }
    tsc_value_t timeout_value = tsc_value_get_prop(options, tsc_str_from_lit("timeout", 7));
    double timeout_ms = 0.0;
    bool timeout_set = false;
    if (!tsc_value_is_nullish(timeout_value)) {
        if (!tsc_value_number_is_finite(timeout_value) || tsc_value_as_num(timeout_value) < 0.0) {
            tsc_throw_str(tsc_str_from_cstr("net.connect options.timeout must be a non-negative finite number"));
        }
        timeout_ms = tsc_value_as_num(timeout_value);
        timeout_set = true;
    }
    tsc_value_t abort_signal = tsc_value_get_prop(options, tsc_str_from_lit("signal", 6));
    tsc_net_connect_socket_options_t socket_options;
    memset(&socket_options, 0, sizeof(socket_options));
    tsc_value_t no_delay_value = tsc_value_get_prop(options, tsc_str_from_lit("noDelay", 7));
    if (!tsc_value_is_nullish(no_delay_value)) {
        if (!value_is_box(no_delay_value) ||
            (value_tag(no_delay_value) != TSC_VALUE_TAG_FALSE && value_tag(no_delay_value) != TSC_VALUE_TAG_TRUE)) {
            tsc_throw_str(tsc_str_from_cstr("net.connect options.noDelay must be a boolean"));
        }
        socket_options.no_delay = tsc_value_as_bool(no_delay_value);
        socket_options.no_delay_set = true;
    }
    tsc_value_t keep_alive_value = tsc_value_get_prop(options, tsc_str_from_lit("keepAlive", 9));
    if (!tsc_value_is_nullish(keep_alive_value)) {
        if (!value_is_box(keep_alive_value) ||
            (value_tag(keep_alive_value) != TSC_VALUE_TAG_FALSE && value_tag(keep_alive_value) != TSC_VALUE_TAG_TRUE)) {
            tsc_throw_str(tsc_str_from_cstr("net.connect options.keepAlive must be a boolean"));
        }
        socket_options.keep_alive = tsc_value_as_bool(keep_alive_value);
        socket_options.keep_alive_set = true;
    }
    tsc_value_t keep_alive_delay_value = tsc_value_get_prop(options, tsc_str_from_lit("keepAliveInitialDelay", 21));
    if (!tsc_value_is_nullish(keep_alive_delay_value)) {
        if (!tsc_value_number_is_finite(keep_alive_delay_value) || tsc_value_as_num(keep_alive_delay_value) < 0.0) {
            tsc_throw_str(tsc_str_from_cstr("net.connect options.keepAliveInitialDelay must be a non-negative finite number"));
        }
        socket_options.keep_alive_initial_delay = tsc_value_as_num(keep_alive_delay_value);
        socket_options.keep_alive_initial_delay_set = true;
    }
    return tsc_net_connect_internal(tsc_value_as_num(port_value), host, address_family, local_address, local_port, local_port_set, timeout_ms, timeout_set, abort_signal, &socket_options, connect_listener, NULL);
}

static tsc_value_t tsc_net_tls_connect_internal(double port, tsc_str_t* host, bool reject_unauthorized, tsc_str_t* servername, tsc_value_t connect_listener, tsc_net_socket_t** out_socket) {
    tsc_os_text_check(host, "property 'options.host'", TSC_OS_TEXT_STRING);
    tsc_os_text_check(servername, "property 'options.servername'", TSC_OS_TEXT_STRING);
    if (!tsc_value_number_is_finite(tsc_value_num(port)) || !tsc_value_number_is_integer(tsc_value_num(port)) || port < 1.0 || port > 65535.0) {
        tsc_throw_str(tsc_str_from_cstr("https.request port must be an integer from 1 to 65535"));
    }
    if (!tsc_value_is_undefined(connect_listener) && !tsc_value_is_nullish(connect_listener) && !tsc_value_is_callable(connect_listener)) {
        tsc_throw_str(tsc_str_from_cstr("https.request connect listener must be a function"));
    }
    struct in_addr address;
    if (!tsc_net_resolve_ipv4(host, &address)) {
        tsc_throw_str(tsc_str_from_cstr("https.request host could not be resolved"));
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || !tsc_net_set_nonblocking(fd)) {
        int error = errno;
        if (fd >= 0) close(fd);
        char message[128];
        snprintf(message, sizeof(message), "https.request socket initialization failed: %s", strerror(error));
        tsc_throw_str(tsc_str_from_cstr(message));
    }
    struct sockaddr_in endpoint;
    memset(&endpoint, 0, sizeof(endpoint));
    endpoint.sin_family = AF_INET;
    endpoint.sin_addr = address;
    endpoint.sin_port = htons((uint16_t)port);
    int result = tsc_net_guarded_connect(fd, (struct sockaddr*)&endpoint, sizeof(endpoint));
    bool connecting = result != 0;
    if (result != 0 && errno != EINPROGRESS) {
        int error = errno;
        close(fd);
        tsc_throw_str(tsc_str_from_cstr(strerror(error)));
    }

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) {
        close(fd);
        tsc_throw_str(tsc_str_from_cstr("https.request TLS context initialization failed"));
    }
    if (reject_unauthorized) {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
        (void)SSL_CTX_set_default_verify_paths(ctx);
    } else {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
    }
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    SSL_CTX_set_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif
    SSL* ssl = SSL_new(ctx);
    if (!ssl) {
        SSL_CTX_free(ctx);
        close(fd);
        tsc_throw_str(tsc_str_from_cstr("https.request TLS session initialization failed"));
    }
    if (SSL_set_fd(ssl, fd) != 1) {
        SSL_free(ssl);
        SSL_CTX_free(ctx);
        close(fd);
        tsc_throw_str(tsc_str_from_cstr("https.request TLS socket initialization failed"));
    }
    const tsc_str_t* tls_servername = servername && servername->len > 0 ? servername : host;
    char* servername_cstr = cstr_dup(tls_servername ? tls_servername : tsc_str_from_lit("localhost", 9));
    (void)SSL_set_tlsext_host_name(ssl, servername_cstr);
    if (reject_unauthorized) (void)SSL_set1_host(ssl, servername_cstr);
    free(servername_cstr);
    SSL_set_connect_state(ssl);

    tsc_net_socket_t* socket = NULL;
    tsc_value_t socket_value = tsc_net_socket_new(fd, connecting, true, &socket);
    socket->tls = true;
    socket->tls_handshake_complete = false;
    socket->tls_want_write = true;
    socket->tls_ctx = ctx;
    socket->tls_ssl = ssl;
    if (tsc_value_is_callable(connect_listener)) {
        tsc_net_register_listener(&socket->event, "connect", connect_listener, true);
    }
    if (out_socket) *out_socket = socket;
    return socket_value;
}

tsc_value_t tsc_net_tls_connect(double port, tsc_str_t* host, bool reject_unauthorized, tsc_str_t* servername, tsc_value_t connect_listener) {
    return tsc_net_tls_connect_internal(port, host, reject_unauthorized, servername, connect_listener, NULL);
}

static SSL_CTX* tsc_https_server_tls_context(tsc_value_t options) {
    if (!tsc_value_is_object(options)) {
        tsc_throw_str(tsc_str_from_cstr("https.createServer options must be an object"));
    }
    tsc_str_t* certificate_text = tsc_value_as_string(tsc_value_get_prop(options, tsc_str_from_lit("cert", 4)));
    tsc_str_t* private_key_text = tsc_value_as_string(tsc_value_get_prop(options, tsc_str_from_lit("key", 3)));
    if (!certificate_text || !private_key_text) {
        tsc_throw_str(tsc_str_from_cstr("https.createServer options require string key and cert values"));
    }

    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) {
        tsc_throw_str(tsc_str_from_cstr("https.createServer TLS context initialization failed"));
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    SSL_CTX_set_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif

    BIO* certificate_bio = certificate_text->len <= (size_t)INT_MAX ? BIO_new_mem_buf(certificate_text->data, (int)certificate_text->len) : NULL;
    X509* certificate = certificate_bio ? PEM_read_bio_X509(certificate_bio, NULL, 0, NULL) : NULL;
    if (!certificate_bio || !certificate || SSL_CTX_use_certificate(ctx, certificate) != 1) {
        if (certificate) X509_free(certificate);
        if (certificate_bio) BIO_free(certificate_bio);
        SSL_CTX_free(ctx);
        tsc_throw_str(tsc_str_from_cstr("https.createServer certificate must be PEM encoded"));
    }
    X509_free(certificate);
    BIO_free(certificate_bio);

    BIO* private_key_bio = private_key_text->len <= (size_t)INT_MAX ? BIO_new_mem_buf(private_key_text->data, (int)private_key_text->len) : NULL;
    EVP_PKEY* private_key = private_key_bio ? PEM_read_bio_PrivateKey(private_key_bio, NULL, 0, NULL) : NULL;
    if (!private_key_bio || !private_key || SSL_CTX_use_PrivateKey(ctx, private_key) != 1 || SSL_CTX_check_private_key(ctx) != 1) {
        if (private_key) EVP_PKEY_free(private_key);
        if (private_key_bio) BIO_free(private_key_bio);
        SSL_CTX_free(ctx);
        tsc_throw_str(tsc_str_from_cstr("https.createServer private key must be PEM encoded and match cert"));
    }
    EVP_PKEY_free(private_key);
    BIO_free(private_key_bio);
    return ctx;
}

/* ---------------- http/1.1 server transport ---------------- */

#define TSC_HTTP_MAX_REQUEST 65536
#define TSC_HTTP_MAX_RESPONSE 65536

typedef struct tsc_http_server_state {
    tsc_value_t request_listener;
} tsc_http_server_state_t;

typedef struct tsc_http_connection_state {
    tsc_value_t socket;
    tsc_value_t request_listener;
    tsc_object_t* request_object;
    char* input;
    size_t input_len;
    size_t request_consumed;
    bool request_active;
    bool request_keep_alive;
    bool handled;
} tsc_http_connection_state_t;

typedef struct tsc_http_timeout_context tsc_http_timeout_context_t;

typedef struct tsc_http_response_state {
    tsc_child_event_target_t event;
    tsc_value_t socket;
    tsc_http_connection_state_t* connection;
    size_t request_consumed;
    tsc_value_t value;
    tsc_object_t* object;
    tsc_value_t headers;
    tsc_object_t* headers_object;
    tsc_value_t trailers;
    tsc_object_t* trailers_object;
    char* body;
    size_t body_len;
    bool ended;
    bool headers_sent;
    bool chunked_stream;
    bool keep_alive;
    tsc_value_t drain_listener;
    tsc_http_timeout_context_t* timeout_context;
} tsc_http_response_state_t;

static bool tsc_http_equal_ci(const tsc_str_t* value, const char* literal) {
    if (!value || !literal) return false;
    size_t len = strlen(literal);
    if (value->len != len) return false;
    for (size_t i = 0; i < len; i++) {
        if (tolower((unsigned char)value->data[i]) != tolower((unsigned char)literal[i])) return false;
    }
    return true;
}

static bool tsc_http_header_names_equal(const tsc_str_t* left, const tsc_str_t* right) {
    if (!left || !right || left->len != right->len) return false;
    for (size_t i = 0; i < left->len; i++) {
        if (tolower((unsigned char)left->data[i]) != tolower((unsigned char)right->data[i])) return false;
    }
    return true;
}

static size_t tsc_http_find_header_end(const char* data, size_t len) {
    if (!data || len < 4) return SIZE_MAX;
    for (size_t i = 0; i + 3 < len; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n' && data[i + 2] == '\r' && data[i + 3] == '\n') return i;
    }
    return SIZE_MAX;
}

static const char* tsc_http_status_text(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default: return "";
    }
}

static bool tsc_http_has_header(tsc_value_t headers, const char* name) {
    tsc_array_t* keys = tsc_value_object_keys(headers);
    if (!keys) return false;
    for (size_t i = 0; i < keys->len; i++) {
        tsc_str_t* key = ((tsc_str_t**)keys->data)[i];
        if (tsc_http_equal_ci(key, name)) return true;
    }
    return false;
}

static tsc_str_t* tsc_http_find_header_key(tsc_value_t headers, const tsc_str_t* name) {
    tsc_array_t* keys = tsc_value_object_keys(headers);
    for (size_t i = 0; keys && i < keys->len; i++) {
        tsc_str_t* key = ((tsc_str_t**)keys->data)[i];
        if (tsc_http_header_names_equal(key, name)) return key;
    }
    return NULL;
}

static tsc_value_t tsc_http_get_header_value(tsc_value_t headers, const tsc_str_t* name) {
    tsc_str_t* key = tsc_http_find_header_key(headers, name);
    return key ? tsc_value_get_prop(headers, key) : tsc_value_undefined();
}

static void tsc_http_set_header_value(tsc_object_t* headers, tsc_str_t* name, tsc_value_t value) {
    if (!headers || !name) return;
    tsc_value_t headers_value = tsc_value_object(headers);
    tsc_str_t* existing = tsc_http_find_header_key(headers_value, name);
    if (existing) {
        (void)tsc_object_delete(headers, existing);
    }
    tsc_object_set(headers, name, value);
}

static bool tsc_http_remove_header_value(tsc_object_t* headers, const tsc_str_t* name) {
    if (!headers || !name) return false;
    tsc_str_t* existing = tsc_http_find_header_key(tsc_value_object(headers), name);
    return existing ? tsc_object_delete(headers, existing) : false;
}

static void tsc_http_copy_trailer_headers(tsc_object_t* target, tsc_value_t source, const char* label) {
    if (!target || !tsc_value_is_object(source)) {
        tsc_throw_str(tsc_str_from_cstr(label ? label : "http.addTrailers expects an object"));
        return;
    }
    tsc_array_t* keys = tsc_value_object_keys(source);
    for (size_t i = 0; keys && i < keys->len; i++) {
        tsc_str_t* name = ((tsc_str_t**)keys->data)[i];
        tsc_value_t value = tsc_value_get_prop(source, name);
        tsc_str_t* text = tsc_value_to_string(value);
        tsc_http_validate_header_name(name);
        tsc_http_validate_header_value(name, text);
        tsc_http_set_header_value(target, name, tsc_value_string(text));
    }
}

static tsc_str_t* tsc_http_header_block(tsc_value_t headers) {
    tsc_str_t* result = tsc_str_from_lit("", 0);
    tsc_array_t* keys = tsc_value_object_keys(headers);
    if (!keys) return result;
    for (size_t i = 0; i < keys->len; i++) {
        tsc_str_t* key = ((tsc_str_t**)keys->data)[i];
        tsc_str_t* value = tsc_value_to_string(tsc_value_get_prop(headers, key));
        result = tsc_str_concat_n(5, result, key, tsc_str_from_lit(": ", 2), value, tsc_str_from_lit("\r\n", 2));
    }
    return result;
}

static bool tsc_http_token_list_contains(const char* data, size_t len, const char* token) {
    if (!data || !token) return false;
    size_t token_len = strlen(token);
    size_t cursor = 0;
    while (cursor < len) {
        while (cursor < len && (data[cursor] == ',' || isspace((unsigned char)data[cursor]))) cursor++;
        size_t start = cursor;
        while (cursor < len && data[cursor] != ',') cursor++;
        size_t end = cursor;
        while (end > start && isspace((unsigned char)data[end - 1])) end--;
        if (end - start == token_len) {
            bool equal = true;
            for (size_t i = 0; i < token_len; i++) {
                if (tolower((unsigned char)data[start + i]) != tolower((unsigned char)token[i])) {
                    equal = false;
                    break;
                }
            }
            if (equal) return true;
        }
        if (cursor < len) cursor++;
    }
    return false;
}

static bool tsc_http_header_value_contains(tsc_value_t headers, const char* name, const char* token) {
    tsc_array_t* keys = tsc_value_object_keys(headers);
    for (size_t i = 0; keys && i < keys->len; i++) {
        tsc_str_t* key = ((tsc_str_t**)keys->data)[i];
        if (!tsc_http_equal_ci(key, name)) continue;
        tsc_str_t* value = tsc_value_as_string(tsc_value_get_prop(headers, key));
        if (value && tsc_http_token_list_contains(value->data, value->len, token)) return true;
    }
    return false;
}

static size_t tsc_http_find_crlf(const char* data, size_t len, size_t start) {
    if (!data || start >= len) return SIZE_MAX;
    for (size_t i = start; i + 1 < len; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n') return i;
    }
    return SIZE_MAX;
}

static bool tsc_http_parse_trailer_block(
    const char* data,
    size_t len,
    tsc_object_t** trailers_out,
    size_t* consumed
) {
    if (!data || !trailers_out || !consumed) return false;
    size_t header_end = tsc_http_find_header_end(data, len);
    if (header_end == SIZE_MAX) return false;
    tsc_object_t* trailers = tsc_object_new();
    size_t cursor = 0;
    while (cursor < header_end) {
        size_t line_end = tsc_http_find_crlf(data, len, cursor);
        if (line_end == SIZE_MAX || line_end > header_end) return false;
        size_t line_len = line_end - cursor;
        char* colon = memchr(data + cursor, ':', line_len);
        if (!colon) return false;
        size_t name_len = (size_t)(colon - (data + cursor));
        size_t value_start = name_len + 1;
        while (value_start < line_len && isspace((unsigned char)data[cursor + value_start])) value_start++;
        size_t value_len = line_len - value_start;
        char name[256] = { 0 };
        if (name_len == 0 || name_len >= sizeof(name)) return false;
        for (size_t i = 0; i < name_len; i++) name[i] = (char)tolower((unsigned char)data[cursor + i]);
        tsc_object_set(
            trailers,
            tsc_str_from_cstr(name),
            tsc_value_string(tsc_str_from_lit(data + cursor + value_start, value_len))
        );
        cursor = line_end + 2;
    }
    *trailers_out = trailers;
    *consumed = header_end + 4;
    return true;
}

static bool tsc_http_decode_chunked(
    const char* data,
    size_t len,
    char* output,
    size_t max_body,
    size_t* out_len,
    bool* complete,
    size_t* consumed,
    tsc_object_t** trailers_out
) {
    if (!data || !output || !out_len || !complete || !consumed || !trailers_out) return false;
    *out_len = 0;
    *complete = false;
    *consumed = 0;
    *trailers_out = NULL;
    size_t cursor = 0;
    while (cursor < len) {
        size_t line_end = tsc_http_find_crlf(data, len, cursor);
        if (line_end == SIZE_MAX) return true;
        size_t line_len = line_end - cursor;
        if (line_len == 0 || line_len >= 64) return false;
        char size_text[64] = { 0 };
        memcpy(size_text, data + cursor, line_len);
        char* extension = strchr(size_text, ';');
        if (extension) *extension = '\0';
        char* size_start = size_text;
        while (*size_start && isspace((unsigned char)*size_start)) size_start++;
        char* size_end = size_start + strlen(size_start);
        while (size_end > size_start && isspace((unsigned char)size_end[-1])) *--size_end = '\0';
        if (*size_start == '\0') return false;
        char* parsed_end = NULL;
        unsigned long long chunk_size = strtoull(size_start, &parsed_end, 16);
        if (parsed_end == size_start || *parsed_end != '\0' || chunk_size > max_body - *out_len) return false;
        cursor = line_end + 2;
        if (chunk_size == 0) {
            if (len - cursor >= 2 && data[cursor] == '\r' && data[cursor + 1] == '\n') {
                *consumed = cursor + 2;
                *trailers_out = tsc_object_new();
                *complete = true;
                return true;
            }
            size_t trailer_end = tsc_http_find_header_end(data + cursor, len - cursor);
            if (trailer_end != SIZE_MAX) {
                size_t trailer_consumed = 0;
                if (!tsc_http_parse_trailer_block(data + cursor, len - cursor, trailers_out, &trailer_consumed)) return false;
                *consumed = cursor + trailer_consumed;
                *complete = true;
                return true;
            }
            return true;
        }
        if (chunk_size > len - cursor) return true;
        if (len - cursor - (size_t)chunk_size < 2) return true;
        memcpy(output + *out_len, data + cursor, (size_t)chunk_size);
        *out_len += (size_t)chunk_size;
        cursor += (size_t)chunk_size;
        if (data[cursor] != '\r' || data[cursor + 1] != '\n') return false;
        cursor += 2;
    }
    return true;
}

static tsc_value_t tsc_http_attach_socket_listener(tsc_value_t socket, const char* event_name, tsc_generic_function_t callback, void* env, double arity, const char* name) {
    tsc_value_t on = tsc_value_get_prop(socket, tsc_str_from_lit("on", 2));
    if (!tsc_value_is_callable(on)) return tsc_value_undefined();
    tsc_array_t* args = tsc_array_new(sizeof(tsc_value_t), 2);
    tsc_value_t event = tsc_value_string(tsc_str_from_cstr(event_name));
    tsc_value_t listener = tsc_value_function_generic_named(callback, env, arity, tsc_str_from_cstr(name));
    tsc_array_push_value(args, event);
    tsc_array_push_value(args, listener);
    (void)tsc_value_apply_function(on, socket, tsc_value_array(args));
    return listener;
}

static void tsc_http_detach_socket_listener(tsc_value_t socket, const char* event_name, tsc_value_t listener) {
    if (tsc_value_is_undefined(listener)) return;
    tsc_value_t off = tsc_value_get_prop(socket, tsc_str_from_lit("off", 3));
    if (!tsc_value_is_callable(off)) return;
    tsc_array_t* args = tsc_array_new(sizeof(tsc_value_t), 2);
    tsc_array_push_value(args, tsc_value_string(tsc_str_from_cstr(event_name)));
    tsc_array_push_value(args, listener);
    (void)tsc_value_apply_function(off, socket, tsc_value_array(args));
}

struct tsc_http_timeout_context {
    tsc_child_event_target_t* target;
    tsc_value_t socket;
    tsc_value_t timeout_listener;
    const char* api_name;
};

static tsc_value_t tsc_http_forward_timeout(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_http_timeout_context_t* context = (tsc_http_timeout_context_t*)env;
    if (!context || !context->target || !context->target->emitter) return tsc_value_undefined();
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(context->target->emitter, tsc_str_from_lit("timeout", 7), empty);
    return tsc_value_undefined();
}

static tsc_http_timeout_context_t* tsc_http_timeout_context_new(
    tsc_child_event_target_t* target,
    tsc_value_t socket,
    const char* listener_name,
    const char* api_name
) {
    tsc_http_timeout_context_t* context = (tsc_http_timeout_context_t*)TSC_GC_MALLOC(sizeof(tsc_http_timeout_context_t));
    context->target = target;
    context->socket = socket;
    context->api_name = api_name;
    context->timeout_listener = tsc_http_attach_socket_listener(
        socket,
        "timeout",
        tsc_http_forward_timeout,
        context,
        0.0,
        listener_name
    );
    return context;
}

static void tsc_http_set_socket_timeout(tsc_value_t socket, double timeout_ms) {
    tsc_value_t set_timeout = tsc_value_get_prop(socket, tsc_str_from_lit("setTimeout", 10));
    if (!tsc_value_is_callable(set_timeout)) return;
    tsc_array_t* args = tsc_array_new(sizeof(tsc_value_t), 1);
    tsc_array_push_value(args, tsc_value_num(timeout_ms));
    (void)tsc_value_apply_function(set_timeout, socket, tsc_value_array(args));
}

static tsc_value_t tsc_http_message_set_timeout(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_timeout_context_t* context = (tsc_http_timeout_context_t*)env;
    const char* api_name = context && context->api_name ? context->api_name : "http.Message.setTimeout";
    char message[192];
    if (!context || !args || args->len < 1 || !tsc_value_number_is_finite(TSC_ARR(tsc_value_t, args, 0)) ||
        tsc_value_as_num(TSC_ARR(tsc_value_t, args, 0)) < 0.0) {
        snprintf(message, sizeof(message), "%s timeout must be a non-negative finite number", api_name);
        tsc_throw_str(tsc_str_from_cstr(message));
    }
    if (args->len > 1 && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 1)) &&
        !tsc_value_is_callable(TSC_ARR(tsc_value_t, args, 1))) {
        snprintf(message, sizeof(message), "%s callback must be callable", api_name);
        tsc_throw_str(tsc_str_from_cstr(message));
    }
    if (args->len > 1 && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 1))) {
        tsc_net_register_listener(context->target, "timeout", TSC_ARR(tsc_value_t, args, 1), false);
    }
    tsc_http_set_socket_timeout(context->socket, tsc_value_as_num(TSC_ARR(tsc_value_t, args, 0)));
    return this_arg;
}

static void tsc_http_timeout_context_dispose(tsc_http_timeout_context_t* context) {
    if (!context) return;
    tsc_http_detach_socket_listener(context->socket, "timeout", context->timeout_listener);
    context->timeout_listener = tsc_value_undefined();
    tsc_http_set_socket_timeout(context->socket, 0.0);
}

static bool tsc_http_value_bytes(tsc_value_t value, const char** data, size_t* len) {
    tsc_str_t* text = tsc_value_as_string(value);
    if (text) {
        if (data) *data = text->data;
        if (len) *len = text->len;
        return true;
    }
    tsc_buffer_t* buffer = tsc_value_as_buffer(value);
    if (buffer) {
        if (data) *data = (const char*)buffer->data;
        if (len) *len = buffer->len;
        return true;
    }
    return false;
}

static void tsc_http_socket_end(tsc_value_t socket, tsc_str_t* data) {
    tsc_value_t end = tsc_value_get_prop(socket, tsc_str_from_lit("end", 3));
    if (!tsc_value_is_callable(end)) return;
    tsc_array_t* args = tsc_array_new(sizeof(tsc_value_t), 1);
    tsc_array_push_value(args, tsc_value_string(data ? data : tsc_str_from_lit("", 0)));
    (void)tsc_value_apply_function(end, socket, tsc_value_array(args));
}

static bool tsc_http_socket_write(tsc_value_t socket, tsc_str_t* data) {
    tsc_value_t write = tsc_value_get_prop(socket, tsc_str_from_lit("write", 5));
    if (!tsc_value_is_callable(write)) return false;
    tsc_array_t* args = tsc_array_new(sizeof(tsc_value_t), 1);
    tsc_array_push_value(args, tsc_value_string(data ? data : tsc_str_from_lit("", 0)));
    return tsc_value_as_bool(tsc_value_apply_function(write, socket, tsc_value_array(args)));
}

typedef struct tsc_http_drain_bridge {
    tsc_child_event_target_t* target;
    tsc_value_t socket;
} tsc_http_drain_bridge_t;

static void tsc_http_sync_writable_props(tsc_child_event_target_t* target, tsc_value_t socket) {
    if (!target || !target->value) return;
    tsc_value_t high_water_mark = tsc_value_get_prop(socket, tsc_str_from_lit("writableHighWaterMark", 21));
    tsc_value_t writable_length = tsc_value_get_prop(socket, tsc_str_from_lit("writableLength", 14));
    tsc_value_t need_drain = tsc_value_get_prop(socket, tsc_str_from_lit("writableNeedDrain", 17));
    if (tsc_value_is_undefined(high_water_mark)) high_water_mark = tsc_value_num(16384.0);
    if (tsc_value_is_undefined(writable_length)) writable_length = tsc_value_num(0.0);
    if (tsc_value_is_undefined(need_drain)) need_drain = tsc_value_bool(false);
    tsc_value_set_prop(target->value, tsc_str_from_lit("writableHighWaterMark", 21), high_water_mark);
    tsc_value_set_prop(target->value, tsc_str_from_lit("writableLength", 14), writable_length);
    tsc_value_set_prop(target->value, tsc_str_from_lit("writableNeedDrain", 17), need_drain);
}

static void tsc_http_set_pending_writable_props(tsc_child_event_target_t* target, size_t length) {
    if (!target || !target->value) return;
    tsc_value_set_prop(target->value, tsc_str_from_lit("writableHighWaterMark", 21), tsc_value_num(16384.0));
    tsc_value_set_prop(target->value, tsc_str_from_lit("writableLength", 14), tsc_value_num((double)length));
    tsc_value_set_prop(target->value, tsc_str_from_lit("writableNeedDrain", 17), tsc_value_bool(length >= 16384));
}

static void tsc_http_emit_forwarded_drain(tsc_child_event_target_t* target, tsc_value_t socket) {
    if (!target || !target->emitter) return;
    tsc_http_sync_writable_props(target, socket);
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(target->emitter, tsc_str_from_lit("drain", 5), empty);
}

static tsc_value_t tsc_http_forward_drain(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_http_drain_bridge_t* bridge = (tsc_http_drain_bridge_t*)env;
    if (!bridge || !bridge->target || !bridge->target->emitter) return tsc_value_undefined();
    tsc_http_emit_forwarded_drain(bridge->target, bridge->socket);
    return tsc_value_undefined();
}

static void tsc_http_attach_drain_bridge(
    tsc_child_event_target_t* target,
    tsc_value_t socket,
    tsc_value_t* listener_out,
    const char* name
) {
    if (!target || !listener_out) return;
    tsc_http_drain_bridge_t* bridge = (tsc_http_drain_bridge_t*)TSC_GC_MALLOC(sizeof(tsc_http_drain_bridge_t));
    bridge->target = target;
    bridge->socket = socket;
    *listener_out = tsc_http_attach_socket_listener(socket, "drain", tsc_http_forward_drain, bridge, 0.0, name);
}

static void tsc_http_server_process_input(tsc_http_connection_state_t* connection);

static bool tsc_http_response_should_keep_alive(const tsc_http_response_state_t* response) {
    return response && response->keep_alive && !tsc_http_header_value_contains(response->headers, "connection", "close");
}

static void tsc_http_connection_finish_response(tsc_http_response_state_t* response) {
    tsc_http_connection_state_t* connection = response ? response->connection : NULL;
    if (!connection || !tsc_http_response_should_keep_alive(response)) return;
    if (response->request_consumed > connection->input_len) {
        connection->request_active = false;
        connection->handled = false;
        return;
    }
    size_t remaining = connection->input_len - response->request_consumed;
    if (remaining > 0) memmove(connection->input, connection->input + response->request_consumed, remaining);
    connection->input_len = remaining;
    connection->input[connection->input_len] = '\0';
    connection->request_consumed = 0;
    connection->request_active = false;
    connection->request_keep_alive = false;
    connection->handled = false;
    tsc_http_server_process_input(connection);
}

static bool tsc_http_response_send_headers(tsc_http_response_state_t* response) {
    if (!response) return false;
    if (response->headers_sent) return true;
    int status = (int)tsc_value_as_num(tsc_value_get_prop(response->value, tsc_str_from_lit("statusCode", 10)));
    if (status <= 0) status = 200;
    char status_line[96];
    snprintf(status_line, sizeof(status_line), "HTTP/1.1 %d %s\r\n", status, tsc_http_status_text(status));
    tsc_str_t* output = tsc_str_concat(tsc_str_from_cstr(status_line), tsc_http_header_block(response->headers));
    if (!response->chunked_stream && !tsc_http_has_header(response->headers, "content-length")) {
        char length_line[64];
        snprintf(length_line, sizeof(length_line), "Content-Length: %zu\r\n", response->body_len);
        output = tsc_str_concat(output, tsc_str_from_cstr(length_line));
    }
    if (!tsc_http_has_header(response->headers, "connection")) {
        output = tsc_str_concat(output, response->keep_alive
            ? tsc_str_from_lit("Connection: keep-alive\r\n", 24)
            : tsc_str_from_lit("Connection: close\r\n", 19));
    }
    output = tsc_str_concat(output, tsc_str_from_lit("\r\n", 2));
    response->headers_sent = true;
    tsc_value_set_prop(response->value, tsc_str_from_lit("headersSent", 11), tsc_value_bool(true));
    return tsc_http_socket_write(response->socket, output);
}

static tsc_value_t tsc_http_response_set_header(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_response_state_t* response = (tsc_http_response_state_t*)env;
    if (!response || !args || args->len < 2) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.setHeader expects name and value"));
    }
    if (response->headers_sent) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.setHeader after headers sent"));
    }
    tsc_str_t* name = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!name) tsc_throw_str(tsc_str_from_cstr("http.ServerResponse header name must be a string"));
    tsc_value_t value = TSC_ARR(tsc_value_t, args, 1);
    tsc_http_validate_header_name(name);
    tsc_str_t* text = tsc_value_to_string(value);
    tsc_http_validate_header_value(name, text);
    tsc_http_set_header_value(response->headers_object, name, tsc_value_string(text));
    return this_arg;
}

static tsc_value_t tsc_http_response_get_header(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_response_state_t* response = (tsc_http_response_state_t*)env;
    if (!response || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.getHeader expects a name"));
    }
    tsc_str_t* name = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!name) tsc_throw_str(tsc_str_from_cstr("http.ServerResponse header name must be a string"));
    tsc_http_validate_header_name(name);
    return tsc_http_get_header_value(response->headers, name);
}

static tsc_value_t tsc_http_response_has_header(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_response_state_t* response = (tsc_http_response_state_t*)env;
    if (!response || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.hasHeader expects a name"));
    }
    tsc_str_t* name = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!name) tsc_throw_str(tsc_str_from_cstr("http.ServerResponse header name must be a string"));
    tsc_http_validate_header_name(name);
    return tsc_value_bool(tsc_http_find_header_key(response->headers, name) != NULL);
}

static tsc_value_t tsc_http_response_remove_header(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_response_state_t* response = (tsc_http_response_state_t*)env;
    if (!response || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.removeHeader expects a name"));
    }
    if (response->headers_sent) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.removeHeader after headers sent"));
    }
    tsc_str_t* name = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!name) tsc_throw_str(tsc_str_from_cstr("http.ServerResponse header name must be a string"));
    tsc_http_validate_header_name(name);
    (void)tsc_http_remove_header_value(response->headers_object, name);
    return tsc_value_undefined();
}

static tsc_value_t tsc_http_response_add_trailers(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_response_state_t* response = (tsc_http_response_state_t*)env;
    if (!response || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.addTrailers expects an object"));
    }
    if (response->ended) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.addTrailers after end"));
    }
    tsc_http_copy_trailer_headers(response->trailers_object, TSC_ARR(tsc_value_t, args, 0), "http.ServerResponse.addTrailers expects an object");
    return this_arg;
}

static tsc_value_t tsc_http_response_write_head(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_response_state_t* response = (tsc_http_response_state_t*)env;
    if (!response || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.writeHead expects a status code"));
    }
    if (response->headers_sent) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.writeHead after headers sent"));
    }
    tsc_value_set_prop(response->value, tsc_str_from_lit("statusCode", 10), tsc_value_num(tsc_value_as_num(TSC_ARR(tsc_value_t, args, 0))));
    if (args->len > 1 && tsc_value_is_object(TSC_ARR(tsc_value_t, args, 1))) {
        tsc_array_t* keys = tsc_value_object_keys(TSC_ARR(tsc_value_t, args, 1));
        for (size_t i = 0; keys && i < keys->len; i++) {
            tsc_str_t* key = ((tsc_str_t**)keys->data)[i];
            tsc_http_set_header_value(response->headers_object, key, tsc_value_get_prop(TSC_ARR(tsc_value_t, args, 1), key));
        }
    }
    return this_arg;
}

static tsc_value_t tsc_http_response_write(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_response_state_t* response = (tsc_http_response_state_t*)env;
    if (!response || response->ended || !args || args->len < 1) return tsc_value_bool(false);
    const char* data = NULL;
    size_t len = 0;
    if (!tsc_http_value_bytes(TSC_ARR(tsc_value_t, args, 0), &data, &len)) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse.write expects string or Buffer"));
    }
    if (tsc_http_header_value_contains(response->headers, "transfer-encoding", "chunked")) {
        response->chunked_stream = true;
        bool accepted = tsc_http_response_send_headers(response);
        char chunk_line[64];
        snprintf(chunk_line, sizeof(chunk_line), "%zx\r\n", len);
        tsc_str_t* chunk = tsc_str_concat_n(4,
            tsc_str_from_cstr(chunk_line),
            tsc_str_from_lit(data, len),
            tsc_str_from_lit("\r\n", 2),
            tsc_str_from_lit("", 0)
        );
        accepted = tsc_http_socket_write(response->socket, chunk) && accepted;
        tsc_http_sync_writable_props(&response->event, response->socket);
        return tsc_value_bool(accepted);
    }
    if (response->body_len + len > TSC_HTTP_MAX_RESPONSE) {
        tsc_throw_str(tsc_str_from_cstr("http.ServerResponse response body exceeds the bounded limit"));
    }
    memcpy(response->body + response->body_len, data, len);
    response->body_len += len;
    tsc_http_sync_writable_props(&response->event, response->socket);
    return tsc_value_bool(true);
}

static tsc_value_t tsc_http_response_end(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_response_state_t* response = (tsc_http_response_state_t*)env;
    if (!response || response->ended) return this_arg;
    if (tsc_http_header_value_contains(response->headers, "transfer-encoding", "chunked")) {
        response->chunked_stream = true;
        if (args && args->len > 0 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0))) {
            (void)tsc_http_response_write(env, this_arg, args);
        }
        (void)tsc_http_response_send_headers(response);
        tsc_str_t* trailer_block = tsc_http_header_block(response->trailers);
        tsc_str_t* terminator = tsc_str_concat_n(
            3,
            tsc_str_from_lit("0\r\n", 3),
            trailer_block,
            tsc_str_from_lit("\r\n", 2)
        );
        tsc_http_socket_write(response->socket, terminator);
        response->ended = true;
        tsc_http_timeout_context_dispose(response->timeout_context);
        if (tsc_http_response_should_keep_alive(response)) {
            tsc_http_connection_finish_response(response);
        } else {
            tsc_http_socket_end(response->socket, NULL);
        }
        return this_arg;
    }
    if (args && args->len > 0 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0))) {
        (void)tsc_http_response_write(env, this_arg, args);
    }
    (void)tsc_http_response_send_headers(response);
    tsc_str_t* output = tsc_str_from_lit(response->body, response->body_len);
    response->ended = true;
    tsc_http_timeout_context_dispose(response->timeout_context);
    if (tsc_http_response_should_keep_alive(response)) {
        tsc_http_socket_write(response->socket, output);
        tsc_http_connection_finish_response(response);
    } else {
        tsc_http_socket_end(response->socket, output);
    }
    tsc_http_sync_writable_props(&response->event, response->socket);
    return this_arg;
}

static tsc_value_t tsc_http_bad_request(tsc_value_t socket) {
    tsc_http_socket_end(socket, tsc_str_from_cstr("HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 11\r\n\r\nBad Request"));
    return tsc_value_undefined();
}

static tsc_value_t tsc_http_make_request_response(tsc_http_connection_state_t* connection, const char* method, const char* target, const char* version, tsc_value_t headers, tsc_value_t trailers, const char* body, size_t body_len, size_t request_consumed, bool keep_alive) {
    tsc_object_t* request_object = tsc_object_new();
    connection->request_object = request_object;
    tsc_object_set(request_object, tsc_str_from_lit("method", 6), tsc_value_string(tsc_str_from_cstr(method)));
    tsc_object_set(request_object, tsc_str_from_lit("url", 3), tsc_value_string(tsc_str_from_cstr(target)));
    tsc_object_set(request_object, tsc_str_from_lit("httpVersion", 11), tsc_value_string(tsc_str_from_cstr(version)));
    tsc_object_set(request_object, tsc_str_from_lit("headers", 7), headers);
    tsc_object_set(request_object, tsc_str_from_lit("trailers", 8), trailers);
    tsc_object_set(request_object, tsc_str_from_lit("body", 4), tsc_value_string(tsc_str_from_lit(body, body_len)));

    tsc_http_response_state_t* response = (tsc_http_response_state_t*)TSC_GC_MALLOC(sizeof(tsc_http_response_state_t));
    memset(response, 0, sizeof(*response));
    response->socket = connection->socket;
    response->connection = connection;
    response->request_consumed = request_consumed;
    response->keep_alive = keep_alive;
    response->headers_object = tsc_object_new();
    response->headers = tsc_value_object(response->headers_object);
    response->trailers_object = tsc_object_new();
    response->trailers = tsc_value_object(response->trailers_object);
    response->body = (char*)TSC_GC_MALLOC(TSC_HTTP_MAX_RESPONSE);
    tsc_object_t* response_object = tsc_object_new();
    response->object = response_object;
    response->value = tsc_value_object(response_object);
    response->event.object = response_object;
    response->event.value = response->value;
    response->event.emitter = tsc_event_emitter_new();
    tsc_child_add_event_methods(response_object, &response->event);
    response->timeout_context = tsc_http_timeout_context_new(&response->event, response->socket, "httpServerTimeout", "http.ServerResponse.setTimeout");
    tsc_object_set(response_object, tsc_str_from_lit("statusCode", 10), tsc_value_num(200.0));
    tsc_object_set(response_object, tsc_str_from_lit("headersSent", 11), tsc_value_bool(false));
    tsc_http_sync_writable_props(&response->event, response->socket);
    tsc_http_attach_drain_bridge(&response->event, response->socket, &response->drain_listener, "httpResponseDrain");
    tsc_object_set(response_object, tsc_str_from_lit("setHeader", 9), tsc_value_function_generic_named(tsc_http_response_set_header, response, 2.0, tsc_str_from_lit("setHeader", 9)));
    tsc_object_set(response_object, tsc_str_from_lit("getHeader", 9), tsc_value_function_generic_named(tsc_http_response_get_header, response, 1.0, tsc_str_from_lit("getHeader", 9)));
    tsc_object_set(response_object, tsc_str_from_lit("hasHeader", 9), tsc_value_function_generic_named(tsc_http_response_has_header, response, 1.0, tsc_str_from_lit("hasHeader", 9)));
    tsc_object_set(response_object, tsc_str_from_lit("removeHeader", 12), tsc_value_function_generic_named(tsc_http_response_remove_header, response, 1.0, tsc_str_from_lit("removeHeader", 12)));
    tsc_object_set(response_object, tsc_str_from_lit("addTrailers", 11), tsc_value_function_generic_named(tsc_http_response_add_trailers, response, 1.0, tsc_str_from_lit("addTrailers", 11)));
    tsc_object_set(response_object, tsc_str_from_lit("writeHead", 9), tsc_value_function_generic_named(tsc_http_response_write_head, response, 1.0, tsc_str_from_lit("writeHead", 9)));
    tsc_object_set(response_object, tsc_str_from_lit("write", 5), tsc_value_function_generic_named(tsc_http_response_write, response, 1.0, tsc_str_from_lit("write", 5)));
    tsc_object_set(response_object, tsc_str_from_lit("end", 3), tsc_value_function_generic_named(tsc_http_response_end, response, 0.0, tsc_str_from_lit("end", 3)));
    tsc_object_set(response_object, tsc_str_from_lit("setTimeout", 10), tsc_value_function_generic_named(tsc_http_message_set_timeout, response->timeout_context, 1.0, tsc_str_from_lit("setTimeout", 10)));

    tsc_array_t* callback_args = tsc_array_new(sizeof(tsc_value_t), 2);
    tsc_array_push_value(callback_args, tsc_value_object(request_object));
    tsc_array_push_value(callback_args, response->value);
    (void)tsc_value_apply_function(connection->request_listener, tsc_value_undefined(), tsc_value_array(callback_args));
    return response->value;
}

static void tsc_http_server_process_input(tsc_http_connection_state_t* connection) {
    if (!connection || connection->request_active) return;
    size_t header_end = tsc_http_find_header_end(connection->input, connection->input_len);
    if (header_end == SIZE_MAX) return;
    char* request_line_end = strstr(connection->input, "\r\n");
    if (!request_line_end || request_line_end > connection->input + header_end) {
        (void)tsc_http_bad_request(connection->socket);
        connection->handled = true;
        return;
    }
    char method[32] = { 0 };
    char target[4096] = { 0 };
    char version[32] = { 0 };
    int scanned = sscanf(connection->input, "%31s %4095s HTTP/%31s", method, target, version);
    if (scanned != 3) {
        (void)tsc_http_bad_request(connection->socket);
        connection->handled = true;
        return;
    }
    tsc_object_t* headers_object = tsc_object_new();
    tsc_value_t headers = tsc_value_object(headers_object);
    size_t content_length = 0;
    bool chunked = false;
    bool request_keep_alive = false;
    size_t cursor = (size_t)(request_line_end - connection->input) + 2;
    while (cursor < header_end) {
        char* line_end = strstr(connection->input + cursor, "\r\n");
        if (!line_end || (size_t)(line_end - connection->input) > header_end) break;
        char* colon = memchr(connection->input + cursor, ':', (size_t)(line_end - (connection->input + cursor)));
        if (!colon) {
            (void)tsc_http_bad_request(connection->socket);
            connection->handled = true;
            return;
        }
        size_t name_len = (size_t)(colon - (connection->input + cursor));
        size_t value_start = name_len + 1;
        while (value_start < (size_t)(line_end - (connection->input + cursor)) && isspace((unsigned char)connection->input[cursor + value_start])) value_start++;
        size_t value_len = (size_t)(line_end - (connection->input + cursor)) - value_start;
        char name[256] = { 0 };
        if (name_len == 0 || name_len >= sizeof(name)) {
            (void)tsc_http_bad_request(connection->socket);
            connection->handled = true;
            return;
        }
        for (size_t i = 0; i < name_len; i++) name[i] = (char)tolower((unsigned char)connection->input[cursor + i]);
        tsc_object_set(headers_object, tsc_str_from_cstr(name), tsc_value_string(tsc_str_from_lit(connection->input + cursor + value_start, value_len)));
        if (strcmp(name, "content-length") == 0) content_length = (size_t)strtoull(connection->input + cursor + value_start, NULL, 10);
        if (strcmp(name, "transfer-encoding") == 0) chunked = tsc_http_token_list_contains(connection->input + cursor + value_start, value_len, "chunked");
        if (strcmp(name, "connection") == 0) request_keep_alive = tsc_http_token_list_contains(connection->input + cursor + value_start, value_len, "keep-alive");
        cursor = (size_t)(line_end - connection->input) + 2;
    }
    size_t body_offset = header_end + 4;
    if (body_offset > connection->input_len) return;
    const char* body = connection->input + body_offset;
    size_t body_len = content_length;
    size_t request_consumed = body_offset + content_length;
    tsc_value_t trailers = tsc_value_object(tsc_object_new());
    void* volatile trailers_gc_root = tsc_value_gc_root(trailers);
    (void)trailers_gc_root;
    char decoded_body[TSC_HTTP_MAX_REQUEST + 1];
    if (chunked) {
        bool complete = false;
        size_t chunked_consumed = 0;
        tsc_object_t* trailer_object = NULL;
        if (!tsc_http_decode_chunked(body, connection->input_len - body_offset, decoded_body, TSC_HTTP_MAX_REQUEST, &body_len, &complete, &chunked_consumed, &trailer_object)) {
            (void)tsc_http_bad_request(connection->socket);
            connection->handled = true;
            return;
        }
        if (!complete) return;
        trailers = tsc_value_object(trailer_object ? trailer_object : tsc_object_new());
        body = decoded_body;
        request_consumed = body_offset + chunked_consumed;
    } else {
        if (connection->input_len - body_offset < content_length) return;
    }
    connection->request_consumed = request_consumed;
    connection->request_keep_alive = request_keep_alive;
    connection->request_active = true;
    connection->handled = true;
    (void)tsc_http_make_request_response(connection, method, target, version, headers, trailers, body, body_len, request_consumed, request_keep_alive);
}

static tsc_value_t tsc_http_server_data(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_connection_state_t* connection = (tsc_http_connection_state_t*)env;
    if (!connection || !args || args->len < 1) return tsc_value_undefined();
    const char* data = NULL;
    size_t len = 0;
    if (!tsc_http_value_bytes(TSC_ARR(tsc_value_t, args, 0), &data, &len)) return tsc_value_undefined();
    if (connection->input_len + len > TSC_HTTP_MAX_REQUEST) {
        (void)tsc_http_bad_request(connection->socket);
        connection->handled = true;
        return tsc_value_undefined();
    }
    memcpy(connection->input + connection->input_len, data, len);
    connection->input_len += len;
    connection->input[connection->input_len] = '\0';
    tsc_http_server_process_input(connection);
    return tsc_value_undefined();
}

static tsc_value_t tsc_http_server_connection(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_server_state_t* server = (tsc_http_server_state_t*)env;
    if (!server || !args || args->len < 1 || !tsc_value_is_callable(server->request_listener)) return tsc_value_undefined();
    tsc_http_connection_state_t* connection = (tsc_http_connection_state_t*)TSC_GC_MALLOC(sizeof(tsc_http_connection_state_t));
    memset(connection, 0, sizeof(*connection));
    connection->socket = TSC_ARR(tsc_value_t, args, 0);
    connection->request_listener = server->request_listener;
    connection->input = (char*)TSC_GC_MALLOC(TSC_HTTP_MAX_REQUEST + 1);
    tsc_http_attach_socket_listener(connection->socket, "data", tsc_http_server_data, connection, 1.0, "httpServerData");
    return tsc_value_undefined();
}

tsc_value_t tsc_http_create_server(tsc_value_t request_listener) {
    if (!tsc_value_is_undefined(request_listener) && !tsc_value_is_nullish(request_listener) && !tsc_value_is_callable(request_listener)) {
        tsc_throw_str(tsc_str_from_cstr("http.createServer request listener must be a function"));
    }
    tsc_http_server_state_t* server = (tsc_http_server_state_t*)TSC_GC_MALLOC(sizeof(tsc_http_server_state_t));
    server->request_listener = request_listener;
    tsc_value_t connection_listener = tsc_value_function_generic_named(tsc_http_server_connection, server, 1.0, tsc_str_from_lit("httpServerConnection", 20));
    return tsc_net_create_server(connection_listener);
}

tsc_value_t tsc_https_create_server(tsc_value_t options, tsc_value_t request_listener) {
    if (!tsc_value_is_undefined(request_listener) && !tsc_value_is_nullish(request_listener) && !tsc_value_is_callable(request_listener)) {
        tsc_throw_str(tsc_str_from_cstr("https.createServer request listener must be a function"));
    }
    tsc_http_server_state_t* server = (tsc_http_server_state_t*)TSC_GC_MALLOC(sizeof(tsc_http_server_state_t));
    server->request_listener = request_listener;
    tsc_value_t connection_listener = tsc_value_function_generic_named(tsc_http_server_connection, server, 1.0, tsc_str_from_lit("httpsServerConnection", 21));
    SSL_CTX* ctx = tsc_https_server_tls_context(options);
    return tsc_net_create_server_tls(connection_listener, ctx);
}

typedef struct tsc_http_client_state tsc_http_client_state_t;
typedef struct tsc_http_client_pool_entry tsc_http_client_pool_entry_t;

struct tsc_http_client_pool_entry {
    tsc_value_t socket;
    tsc_object_t* socket_object;
    tsc_net_socket_t* native_socket;
    tsc_http_client_state_t* active;
    tsc_str_t* hostname;
    tsc_str_t* servername;
    double port;
    bool tls;
    bool reject_unauthorized;
    bool stale;
    double idle_timer;
    tsc_value_t end_listener;
    tsc_value_t error_listener;
    tsc_http_client_pool_entry_t* next;
};

struct tsc_http_client_state {
    tsc_child_event_target_t event;
    tsc_value_t socket;
    tsc_object_t* socket_object;
    tsc_object_t* options_object;
    tsc_object_t* headers_object;
    tsc_object_t* request_trailers_object;
    void** header_value_roots;
    size_t header_value_root_len;
    tsc_object_t* response_object;
    tsc_child_event_target_t response_event;
    void* response_listener_identity;
    tsc_str_t* hostname;
    tsc_str_t* path;
    tsc_str_t* method;
    double port;
    char* body;
    size_t body_len;
    tsc_array_t* request_chunks;
    size_t request_pending_length;
    char* response_input;
    size_t response_input_len;
    char* response_body;
    size_t response_body_len;
    size_t response_cursor;
    size_t response_content_length;
    size_t response_chunk_size;
    tsc_array_t* response_pending_data;
    bool request_ended;
    bool request_sent;
    bool request_headers_sent;
    bool request_end_sent;
    bool response_handled;
    bool response_headers_parsed;
    bool response_has_content_length;
    bool response_chunked;
    bool response_chunk_size_ready;
    bool response_complete;
    bool response_event_emitted;
    bool response_end_pending;
    bool response_keep_alive;
    bool poolable;
    bool pool_release_scheduled;
    bool tls;
    bool destroyed;
    bool aborted;
    tsc_http_client_pool_entry_t* pool_entry;
    tsc_net_socket_t* native_socket;
    tsc_value_t abort_signal;
    void* abort_signal_root;
    bool abort_requested;
    double abort_timer;
    tsc_http_timeout_context_t* timeout_context;
    tsc_value_t data_listener;
    tsc_value_t end_listener;
    tsc_value_t drain_listener;
};

static tsc_http_client_pool_entry_t* g_tsc_http_client_pool = NULL;

static tsc_value_t tsc_http_client_write(void* env, tsc_value_t this_arg, tsc_array_t* args);
static tsc_value_t tsc_http_client_end(void* env, tsc_value_t this_arg, tsc_array_t* args);
static void tsc_http_client_pool_expire(void* env);
static void tsc_http_client_pool_release_deferred(void* env);
static tsc_value_t tsc_http_client_pool_mark_stale(void* env, tsc_value_t this_arg, tsc_array_t* args);

static tsc_value_t tsc_http_client_socket_value(const tsc_http_client_state_t* client) {
    return client && client->socket_object ? tsc_value_object(client->socket_object) : client->socket;
}

static void tsc_http_client_root_header_value(tsc_http_client_state_t* client, tsc_value_t value) {
    if (!client || !value_is_box(value)) return;
    tsc_value_tag_t tag = value_tag(value);
    if (tag != TSC_VALUE_TAG_FUNCTION && tag != TSC_VALUE_TAG_STRING &&
        tag != TSC_VALUE_TAG_ARRAY && tag != TSC_VALUE_TAG_OBJECT) return;
    client->header_value_roots = (void**)TSC_GC_REALLOC(
        client->header_value_roots,
        tsc_alloc_size((size_t)((client->header_value_root_len + 1)), sizeof(void*))
    );
    client->header_value_roots[client->header_value_root_len++] = value_ptr(value);
}

static tsc_value_t tsc_http_client_drain(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client) return tsc_value_undefined();
    tsc_http_emit_forwarded_drain(&client->event, tsc_http_client_socket_value(client));
    return tsc_value_undefined();
}

static bool tsc_http_client_pool_key_matches(
    const tsc_http_client_pool_entry_t* entry,
    const tsc_str_t* hostname,
    double port,
    bool tls,
    bool reject_unauthorized,
    const tsc_str_t* servername
) {
    if (!entry || entry->stale || entry->active || !entry->hostname) return false;
    if (!tsc_str_eq(entry->hostname, hostname) || entry->port != port || entry->tls != tls) return false;
    if (entry->reject_unauthorized != reject_unauthorized) return false;
    if (!entry->servername || !servername) return entry->servername == servername;
    return tsc_str_eq(entry->servername, servername);
}

static void tsc_http_client_pool_unlink(tsc_http_client_pool_entry_t* entry) {
    if (!entry) return;
    tsc_http_client_pool_entry_t** cursor = &g_tsc_http_client_pool;
    while (*cursor) {
        if (*cursor == entry) {
            *cursor = entry->next;
            entry->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_http_client_pool_discard(tsc_http_client_pool_entry_t* entry) {
    if (!entry) return;
    if (entry->idle_timer != 0.0) {
        tsc_clear_timeout(entry->idle_timer);
        entry->idle_timer = 0.0;
    }
    tsc_http_detach_socket_listener(entry->socket, "end", entry->end_listener);
    tsc_http_detach_socket_listener(entry->socket, "error", entry->error_listener);
    entry->end_listener = tsc_value_undefined();
    entry->error_listener = tsc_value_undefined();
    tsc_http_client_pool_unlink(entry);
    entry->stale = true;
    tsc_value_t destroy = tsc_value_get_prop(entry->socket, tsc_str_from_lit("destroy", 7));
    if (tsc_value_is_callable(destroy)) {
        tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
        (void)tsc_value_apply_function(destroy, entry->socket, tsc_value_array(empty));
    }
}

static void tsc_http_client_pool_expire(void* env) {
    tsc_http_client_pool_entry_t* entry = (tsc_http_client_pool_entry_t*)env;
    if (!entry) return;
    entry->idle_timer = 0.0;
    if (!entry->active) tsc_http_client_pool_discard(entry);
}

static tsc_value_t tsc_http_client_pool_mark_stale(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_http_client_pool_entry_t* entry = (tsc_http_client_pool_entry_t*)env;
    if (!entry) return this_arg;
    entry->stale = true;
    if (!entry->active) tsc_http_client_pool_discard(entry);
    return this_arg;
}

static tsc_http_client_pool_entry_t* tsc_http_client_pool_acquire(
    const tsc_str_t* hostname,
    double port,
    bool tls,
    bool reject_unauthorized,
    const tsc_str_t* servername
) {
    tsc_http_client_pool_entry_t* entry = g_tsc_http_client_pool;
    while (entry) {
        tsc_http_client_pool_entry_t* next = entry->next;
        if (entry->stale) {
            tsc_http_client_pool_discard(entry);
        } else if (tsc_http_client_pool_key_matches(entry, hostname, port, tls, reject_unauthorized, servername)) {
            if (entry->idle_timer != 0.0) {
                tsc_clear_timeout(entry->idle_timer);
                entry->idle_timer = 0.0;
            }
            tsc_http_detach_socket_listener(entry->socket, "end", entry->end_listener);
            tsc_http_detach_socket_listener(entry->socket, "error", entry->error_listener);
            entry->end_listener = tsc_value_undefined();
            entry->error_listener = tsc_value_undefined();
            return entry;
        }
        entry = next;
    }
    return NULL;
}

static tsc_http_client_pool_entry_t* tsc_http_client_pool_create(
    tsc_http_client_state_t* client,
    const tsc_str_t* hostname,
    double port,
    bool tls,
    bool reject_unauthorized,
    const tsc_str_t* servername
) {
    if (!client) return NULL;
    tsc_http_client_pool_entry_t* entry = (tsc_http_client_pool_entry_t*)TSC_GC_MALLOC(sizeof(tsc_http_client_pool_entry_t));
    memset(entry, 0, sizeof(*entry));
    entry->socket = client->socket;
    entry->socket_object = client->socket_object
        ? client->socket_object
        : ((value_is_box(client->socket) && value_tag(client->socket) == TSC_VALUE_TAG_OBJECT)
            ? (tsc_object_t*)value_ptr(client->socket)
            : NULL);
    entry->native_socket = client->native_socket;
    entry->active = client;
    entry->hostname = (tsc_str_t*)hostname;
    entry->servername = (tsc_str_t*)servername;
    entry->port = port;
    entry->tls = tls;
    entry->reject_unauthorized = reject_unauthorized;
    entry->end_listener = tsc_value_undefined();
    entry->error_listener = tsc_value_undefined();
    entry->next = g_tsc_http_client_pool;
    g_tsc_http_client_pool = entry;
    return entry;
}

static void tsc_http_client_pool_release(tsc_http_client_state_t* client) {
    if (!client || !client->pool_entry || !client->poolable || !client->response_keep_alive ||
        (!client->response_has_content_length && !client->response_chunked)) return;
    tsc_http_client_pool_entry_t* entry = client->pool_entry;
    if (entry->active != client || entry->stale) return;
    tsc_http_detach_socket_listener(client->socket, "data", client->data_listener);
    tsc_http_detach_socket_listener(client->socket, "end", client->end_listener);
    tsc_http_detach_socket_listener(client->socket, "drain", client->drain_listener);
    client->data_listener = tsc_value_undefined();
    client->end_listener = tsc_value_undefined();
    client->drain_listener = tsc_value_undefined();
    entry->active = NULL;
    client->pool_entry = NULL;
    entry->end_listener = tsc_http_attach_socket_listener(entry->socket, "end", tsc_http_client_pool_mark_stale, entry, 0.0, "httpClientPoolEnd");
    entry->error_listener = tsc_http_attach_socket_listener(entry->socket, "error", tsc_http_client_pool_mark_stale, entry, 1.0, "httpClientPoolError");
    entry->idle_timer = tsc_set_timeout(tsc_http_client_pool_expire, entry, 250.0);
}

static void tsc_http_client_pool_release_deferred(void* env) {
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || !client->pool_release_scheduled) return;
    client->pool_release_scheduled = false;
    tsc_http_client_pool_release(client);
}

static void tsc_http_client_pool_schedule_release(tsc_http_client_state_t* client) {
    if (!client || client->pool_release_scheduled || !client->pool_entry) return;
    client->pool_release_scheduled = true;
    (void)tsc_set_timeout(tsc_http_client_pool_release_deferred, client, 0.0);
}

static void tsc_http_client_emit_error(tsc_http_client_state_t* client, const char* message) {
    if (!client || !client->event.emitter) return;
    tsc_child_emit_one_value(client->event.emitter, "error", tsc_value_string(tsc_str_from_cstr(message)));
}

static tsc_str_t* tsc_http_client_request_headers(tsc_http_client_state_t* client, bool include_content_length) {
    if (!client) return tsc_str_from_lit("", 0);
    tsc_str_t* output = tsc_str_concat_n(5,
        client->method,
        tsc_str_from_lit(" ", 1),
        client->path,
        tsc_str_from_lit(" HTTP/1.1\r\n", 11),
        tsc_str_from_lit("", 0)
    );
    if (!tsc_http_has_header(tsc_value_object(client->headers_object), "host")) {
        if ((!client->tls && client->port == 80.0) || (client->tls && client->port == 443.0)) {
            output = tsc_str_concat_n(4, output, tsc_str_from_lit("Host: ", 6), client->hostname, tsc_str_from_lit("\r\n", 2));
        } else {
            char host_line[128];
            snprintf(host_line, sizeof(host_line), "Host: %s:%d\r\n", client->hostname->data, (int)client->port);
            output = tsc_str_concat(output, tsc_str_from_cstr(host_line));
        }
    }
    output = tsc_str_concat(output, tsc_http_header_block(tsc_value_object(client->headers_object)));
    if (include_content_length && !tsc_http_has_header(tsc_value_object(client->headers_object), "content-length")) {
        char length_line[64];
        snprintf(length_line, sizeof(length_line), "Content-Length: %zu\r\n", client->body_len);
        output = tsc_str_concat(output, tsc_str_from_cstr(length_line));
    }
    if (!tsc_http_has_header(tsc_value_object(client->headers_object), "connection")) {
        output = tsc_str_concat(output, tsc_str_from_lit(
            client->poolable ? "Connection: keep-alive\r\n" : "Connection: close\r\n",
            client->poolable ? 24 : 19
        ));
    }
    return tsc_str_concat(output, tsc_str_from_lit("\r\n", 2));
}

static bool tsc_http_client_try_send(tsc_http_client_state_t* client) {
    if (!client) return false;
    tsc_value_t socket = tsc_http_client_socket_value(client);
    tsc_value_t connecting = tsc_value_get_prop(socket, tsc_str_from_lit("connecting", 10));
    if (tsc_value_is_undefined(connecting) || tsc_value_as_bool(connecting)) {
        return client->request_pending_length < TSC_NET_SOCKET_HIGH_WATER_MARK;
    }

    bool accepted = true;
    bool chunked = tsc_http_header_value_contains(tsc_value_object(client->headers_object), "transfer-encoding", "chunked");
    if (chunked) {
        if (!client->request_headers_sent) {
            accepted = tsc_http_socket_write(socket, tsc_http_client_request_headers(client, false)) && accepted;
            client->request_headers_sent = true;
            client->request_sent = true;
            tsc_value_set_prop(client->event.value, tsc_str_from_lit("headersSent", 11), tsc_value_bool(true));
        }
        client->request_pending_length = 0;
        for (size_t i = 0; client->request_chunks && i < client->request_chunks->len; i++) {
            tsc_str_t* chunk_data = TSC_ARR(tsc_str_t*, client->request_chunks, i);
            if (!chunk_data) continue;
            char chunk_line[64];
            snprintf(chunk_line, sizeof(chunk_line), "%zx\r\n", chunk_data->len);
            tsc_str_t* chunk = tsc_str_concat_n(4,
                tsc_str_from_cstr(chunk_line),
                chunk_data,
                tsc_str_from_lit("\r\n", 2),
                tsc_str_from_lit("", 0)
            );
            accepted = tsc_http_socket_write(socket, chunk) && accepted;
        }
        if (client->request_chunks) client->request_chunks->len = 0;
        if (client->request_ended && !client->request_end_sent) {
            tsc_str_t* trailer_block = tsc_http_header_block(tsc_value_object(client->request_trailers_object));
            tsc_str_t* terminator = tsc_str_concat_n(
                3,
                tsc_str_from_lit("0\r\n", 3),
                trailer_block,
                tsc_str_from_lit("\r\n", 2)
            );
            accepted = tsc_http_socket_write(socket, terminator) && accepted;
            client->request_end_sent = true;
            if (!client->poolable) tsc_http_socket_end(socket, NULL);
        }
        tsc_http_sync_writable_props(&client->event, socket);
        return accepted;
    }
    if (!client->request_ended || client->request_sent) return true;
    tsc_str_t* output = tsc_str_concat(
        tsc_http_client_request_headers(client, true),
        tsc_str_from_lit(client->body, client->body_len)
    );
    client->request_sent = true;
    client->request_headers_sent = true;
    tsc_value_set_prop(client->event.value, tsc_str_from_lit("headersSent", 11), tsc_value_bool(true));
    if (client->poolable) {
        tsc_http_socket_write(socket, output);
        client->request_end_sent = true;
    } else {
        tsc_http_socket_end(socket, output);
    }
    tsc_http_sync_writable_props(&client->event, socket);
    return true;
}

static tsc_value_t tsc_http_client_connect(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_http_client_try_send((tsc_http_client_state_t*)env);
    return tsc_value_undefined();
}

static tsc_value_t tsc_http_client_forward_socket_method(
    tsc_http_client_state_t* client,
    tsc_value_t this_arg,
    tsc_array_t* args,
    const char* method_name
) {
    if (!client) return this_arg;
    tsc_value_t socket = tsc_http_client_socket_value(client);
    tsc_value_t method = tsc_value_get_prop(socket, tsc_str_from_cstr(method_name));
    if (!tsc_value_is_callable(method)) return this_arg;
    size_t arg_len = args ? args->len : 0;
    tsc_array_t* forwarded = tsc_array_new(sizeof(tsc_value_t), arg_len > 0 ? arg_len : 1);
    for (size_t i = 0; i < arg_len; i++) {
        tsc_array_push_value(forwarded, TSC_ARR(tsc_value_t, args, i));
    }
    (void)tsc_value_apply_function(method, socket, tsc_value_array(forwarded));
    return this_arg;
}

static tsc_value_t tsc_http_client_set_no_delay(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    return tsc_http_client_forward_socket_method((tsc_http_client_state_t*)env, this_arg, args, "setNoDelay");
}

static tsc_value_t tsc_http_client_set_socket_keep_alive(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    return tsc_http_client_forward_socket_method((tsc_http_client_state_t*)env, this_arg, args, "setKeepAlive");
}

static tsc_value_t tsc_http_client_write(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || !args || args->len < 1) return tsc_value_bool(false);
    const char* data = NULL;
    size_t len = 0;
    if (!tsc_http_value_bytes(TSC_ARR(tsc_value_t, args, 0), &data, &len)) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.write expects string or Buffer"));
    }
    if (client->request_ended) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.write after end"));
    }
    if (tsc_http_header_value_contains(tsc_value_object(client->headers_object), "transfer-encoding", "chunked")) {
        if (client->body_len + len > TSC_HTTP_MAX_REQUEST) {
            tsc_throw_str(tsc_str_from_cstr("http.ClientRequest request body exceeds the bounded limit"));
        }
        if (len == 0) return tsc_value_bool(true);
        client->body_len += len;
        client->request_pending_length += len;
        tsc_str_t* chunk = tsc_str_from_lit(data, len);
        if (client->request_chunks) tsc_array_push_raw(client->request_chunks, &chunk);
        tsc_value_t connecting = tsc_value_get_prop(tsc_http_client_socket_value(client), tsc_str_from_lit("connecting", 10));
        if (tsc_value_is_undefined(connecting) || tsc_value_as_bool(connecting)) {
            tsc_http_set_pending_writable_props(&client->event, client->request_pending_length);
        }
        return tsc_value_bool(tsc_http_client_try_send(client));
    }
    if (client->body_len + len > TSC_HTTP_MAX_REQUEST) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest request body exceeds the bounded limit"));
    }
    memcpy(client->body + client->body_len, data, len);
    client->body_len += len;
    return tsc_value_bool(true);
}

static tsc_value_t tsc_http_client_set_header(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || !args || args->len < 2) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.setHeader expects name and value"));
    }
    if (client->request_headers_sent) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.setHeader after headers sent"));
    }
    tsc_str_t* name = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!name) tsc_throw_str(tsc_str_from_cstr("http.ClientRequest header name must be a string"));
    tsc_value_t value = TSC_ARR(tsc_value_t, args, 1);
    tsc_http_validate_header_name(name);
    tsc_http_validate_header_value(name, tsc_value_to_string(value));
    tsc_http_set_header_value(client->headers_object, name, value);
    tsc_http_client_root_header_value(client, value);
    client->poolable = !tsc_http_header_value_contains(
        tsc_value_object(client->headers_object),
        "connection",
        "close"
    );
    return this_arg;
}

static tsc_value_t tsc_http_client_get_header(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.getHeader expects a name"));
    }
    tsc_str_t* name = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!name) tsc_throw_str(tsc_str_from_cstr("http.ClientRequest header name must be a string"));
    tsc_http_validate_header_name(name);
    return tsc_http_get_header_value(tsc_value_object(client->headers_object), name);
}

static tsc_value_t tsc_http_client_has_header(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.hasHeader expects a name"));
    }
    tsc_str_t* name = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!name) tsc_throw_str(tsc_str_from_cstr("http.ClientRequest header name must be a string"));
    tsc_http_validate_header_name(name);
    return tsc_value_bool(tsc_http_find_header_key(tsc_value_object(client->headers_object), name) != NULL);
}

static tsc_value_t tsc_http_client_remove_header(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.removeHeader expects a name"));
    }
    if (client->request_headers_sent) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.removeHeader after headers sent"));
    }
    tsc_str_t* name = tsc_value_as_string(TSC_ARR(tsc_value_t, args, 0));
    if (!name) tsc_throw_str(tsc_str_from_cstr("http.ClientRequest header name must be a string"));
    tsc_http_validate_header_name(name);
    (void)tsc_http_remove_header_value(client->headers_object, name);
    client->poolable = !tsc_http_header_value_contains(
        tsc_value_object(client->headers_object),
        "connection",
        "close"
    );
    return tsc_value_undefined();
}

static tsc_value_t tsc_http_client_add_trailers(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || !args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.addTrailers expects an object"));
    }
    if (client->request_ended || client->request_end_sent) {
        tsc_throw_str(tsc_str_from_cstr("http.ClientRequest.addTrailers after end"));
    }
    tsc_http_copy_trailer_headers(client->request_trailers_object, TSC_ARR(tsc_value_t, args, 0), "http.ClientRequest.addTrailers expects an object");
    return this_arg;
}

static tsc_value_t tsc_http_client_end(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || client->request_ended) return this_arg;
    if (args && args->len > 0 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0))) {
        (void)tsc_http_client_write(env, this_arg, args);
    }
    client->request_ended = true;
    tsc_http_client_try_send(client);
    return this_arg;
}

static void tsc_http_client_pool_drop_active(tsc_http_client_state_t* client) {
    if (!client || !client->pool_entry || client->pool_entry->active != client) return;
    tsc_http_client_pool_entry_t* entry = client->pool_entry;
    tsc_http_detach_socket_listener(client->socket, "data", client->data_listener);
    tsc_http_detach_socket_listener(client->socket, "end", client->end_listener);
    tsc_http_detach_socket_listener(client->socket, "drain", client->drain_listener);
    client->data_listener = tsc_value_undefined();
    client->end_listener = tsc_value_undefined();
    client->drain_listener = tsc_value_undefined();
    entry->active = NULL;
    client->pool_entry = NULL;
    tsc_http_client_pool_discard(entry);
}

static tsc_value_t tsc_http_client_destroy(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    tsc_value_t error = tsc_value_undefined();
    tsc_value_t callback = tsc_value_undefined();
    if (args && args->len > 0) {
        tsc_value_t first = TSC_ARR(tsc_value_t, args, 0);
        if (tsc_value_is_callable(first)) {
            callback = first;
        } else {
            if (!tsc_value_is_nullish(first)) error = first;
            if (args->len > 1 && tsc_value_is_callable(TSC_ARR(tsc_value_t, args, 1))) {
                callback = TSC_ARR(tsc_value_t, args, 1);
            }
        }
    }
    if (client && !client->destroyed) {
        client->destroyed = true;
        client->abort_requested = false;
        client->response_handled = true;
        tsc_http_timeout_context_dispose(client->timeout_context);
        if (client->abort_timer != 0.0) {
            tsc_clear_timeout(client->abort_timer);
            client->abort_timer = 0.0;
        }
        if (!tsc_value_is_undefined(error)) {
            tsc_child_emit_one_value(client->event.emitter, "error", error);
        }
        if (client->pool_entry && client->pool_entry->active == client) {
            tsc_http_client_pool_drop_active(client);
            tsc_net_socket_invoke_callback(callback);
            return this_arg;
        }
        tsc_value_t socket = tsc_http_client_socket_value(client);
        tsc_http_detach_socket_listener(socket, "drain", client->drain_listener);
        client->drain_listener = tsc_value_undefined();
        tsc_value_t destroy = tsc_value_get_prop(socket, tsc_str_from_lit("destroy", 7));
        if (tsc_value_is_callable(destroy)) {
            tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
            (void)tsc_value_apply_function(destroy, socket, tsc_value_array(empty));
        }
    }
    tsc_net_socket_invoke_callback(callback);
    return this_arg;
}

static tsc_value_t tsc_http_client_abort_request(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)args;
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || client->destroyed || client->aborted || client->response_complete) return this_arg;
    client->aborted = true;
    tsc_value_set_prop(client->event.value, tsc_str_from_lit("aborted", 7), tsc_value_bool(true));
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_http_client_destroy(client, this_arg, empty);
    (void)tsc_event_emitter_emit(client->event.emitter, tsc_str_from_lit("abort", 5), empty);
    return this_arg;
}

static tsc_value_t tsc_http_client_abort_reason(const tsc_http_client_state_t* client) {
    if (!client || tsc_value_is_nullish(client->abort_signal)) {
        return tsc_abort_error_value();
    }
    tsc_value_t reason = tsc_value_get_prop(client->abort_signal, tsc_str_from_lit("reason", 6));
    return tsc_value_is_undefined(reason) ? tsc_abort_error_value() : reason;
}

static void tsc_http_client_abort_deferred(void* env) {
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client) return;
    client->abort_timer = 0.0;
    if (!client->abort_requested || client->destroyed || client->response_complete) return;
    client->abort_requested = false;
    client->response_handled = true;
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_http_client_destroy(client, client->event.value, empty);
    tsc_child_emit_one_value(client->event.emitter, "error", tsc_http_client_abort_reason(client));
}

static void tsc_http_client_abort(void* env) {
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || client->destroyed || client->response_complete) return;
    client->abort_requested = true;
    if (client->abort_timer == 0.0) {
        client->abort_timer = tsc_set_timeout(tsc_http_client_abort_deferred, client, 0.0);
    }
}

static bool tsc_http_client_response_can_pool(const tsc_http_client_state_t* client) {
    return client && client->poolable && client->response_keep_alive &&
        (client->response_has_content_length || client->response_chunked);
}

static void tsc_http_client_finish_pool_lifecycle(tsc_http_client_state_t* client) {
    if (!client) return;
    if (tsc_http_client_response_can_pool(client)) tsc_http_client_pool_schedule_release(client);
}

static void tsc_http_client_close_unreusable_pool(tsc_http_client_state_t* client) {
    if (!client || tsc_http_client_response_can_pool(client) ||
        !client->pool_entry || client->pool_entry->active != client) return;
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_http_client_destroy(client, client->event.value, empty);
}

static int tsc_http_client_parse_response_headers(tsc_http_client_state_t* client) {
    if (!client || !client->response_input) return -1;
    size_t header_end = tsc_http_find_header_end(client->response_input, client->response_input_len);
    if (header_end == SIZE_MAX) return 0;
    char* status_line_end = strstr(client->response_input, "\r\n");
    if (!status_line_end || (size_t)(status_line_end - client->response_input) > header_end) return -1;
    char version[32] = { 0 };
    char status_message[256] = { 0 };
    int status = 0;
    int scanned = sscanf(client->response_input, "HTTP/%31s %d %255[^\r\n]", version, &status, status_message);
    if (scanned < 2 || status < 100 || status > 999) return -1;
    client->response_keep_alive = strcmp(version, "1.1") == 0;

    tsc_object_t* headers_object = tsc_object_new();
    size_t cursor = (size_t)(status_line_end - client->response_input) + 2;
    while (cursor < header_end) {
        char* line_end = strstr(client->response_input + cursor, "\r\n");
        if (!line_end || (size_t)(line_end - client->response_input) > header_end) return -1;
        char* colon = memchr(client->response_input + cursor, ':', (size_t)(line_end - (client->response_input + cursor)));
        if (!colon) return -1;
        size_t name_len = (size_t)(colon - (client->response_input + cursor));
        size_t line_len = (size_t)(line_end - (client->response_input + cursor));
        size_t value_start = name_len + 1;
        while (value_start < line_len && isspace((unsigned char)client->response_input[cursor + value_start])) value_start++;
        size_t value_len = line_len - value_start;
        char name[256] = { 0 };
        if (name_len == 0 || name_len >= sizeof(name)) return -1;
        for (size_t i = 0; i < name_len; i++) name[i] = (char)tolower((unsigned char)client->response_input[cursor + i]);
        tsc_object_set(headers_object, tsc_str_from_cstr(name), tsc_value_string(tsc_str_from_lit(client->response_input + cursor + value_start, value_len)));
        if (strcmp(name, "content-length") == 0) {
            char length_text[64] = { 0 };
            size_t copy_len = value_len < sizeof(length_text) - 1 ? value_len : sizeof(length_text) - 1;
            memcpy(length_text, client->response_input + cursor + value_start, copy_len);
            char* end = NULL;
            unsigned long long parsed = strtoull(length_text, &end, 10);
            if (end == length_text || *end != '\0' || parsed > TSC_HTTP_MAX_RESPONSE) return -1;
            client->response_content_length = (size_t)parsed;
            client->response_has_content_length = true;
        }
        if (strcmp(name, "transfer-encoding") == 0) {
            client->response_chunked = tsc_http_token_list_contains(client->response_input + cursor + value_start, value_len, "chunked");
        }
        if (strcmp(name, "connection") == 0) {
            if (tsc_http_token_list_contains(client->response_input + cursor + value_start, value_len, "close")) {
                client->response_keep_alive = false;
            } else if (tsc_http_token_list_contains(client->response_input + cursor + value_start, value_len, "keep-alive")) {
                client->response_keep_alive = true;
            }
        }
        cursor = (size_t)(line_end - client->response_input) + 2;
    }

    tsc_object_t* response_object = tsc_object_new();
    client->response_object = response_object;
    client->response_event.object = response_object;
    client->response_event.value = tsc_value_object(response_object);
    client->response_event.emitter = tsc_event_emitter_new();
    tsc_child_add_event_methods(response_object, &client->response_event);
    tsc_object_set(response_object, tsc_str_from_lit("statusCode", 10), tsc_value_num((double)status));
    /* Fresh boxed values must be pinned: the key interning beside them can
     * allocate (and therefore collect) before the callee roots its params. */
    tsc_value_t status_message_value = tsc_value_string(tsc_str_from_cstr(scanned >= 3 ? status_message : ""));
    void* volatile status_message_gc_root = tsc_value_gc_root(status_message_value);
    (void)status_message_gc_root;
    tsc_object_set(response_object, tsc_str_from_lit("statusMessage", 13), status_message_value);
    tsc_value_t http_version_value = tsc_value_string(tsc_str_from_cstr(version));
    void* volatile http_version_gc_root = tsc_value_gc_root(http_version_value);
    (void)http_version_gc_root;
    tsc_object_set(response_object, tsc_str_from_lit("httpVersion", 11), http_version_value);
    tsc_object_set(response_object, tsc_str_from_lit("headers", 7), tsc_value_object(headers_object));
    tsc_value_t trailers_value = tsc_value_object(tsc_object_new());
    void* volatile trailers_gc_root = tsc_value_gc_root(trailers_value);
    (void)trailers_gc_root;
    tsc_object_set(response_object, tsc_str_from_lit("trailers", 8), trailers_value);
    tsc_value_t body_value = tsc_value_string(tsc_str_from_lit("", 0));
    void* volatile body_gc_root = tsc_value_gc_root(body_value);
    (void)body_gc_root;
    tsc_object_set(response_object, tsc_str_from_lit("body", 4), body_value);
    client->response_body_len = 0;
    client->response_cursor = header_end + 4;
    client->response_chunk_size = 0;
    client->response_chunk_size_ready = false;
    client->response_headers_parsed = true;
    return 1;
}

static bool tsc_http_client_append_response_body(tsc_http_client_state_t* client, const char* data, size_t len) {
    if (!client || !client->response_body || len > TSC_HTTP_MAX_RESPONSE - client->response_body_len) return false;
    if (len > 0) {
        memcpy(client->response_body + client->response_body_len, data, len);
        client->response_body_len += len;
        client->response_body[client->response_body_len] = '\0';
        tsc_object_set(client->response_object, tsc_str_from_lit("body", 4), tsc_value_string(tsc_str_from_lit(client->response_body, client->response_body_len)));
        tsc_str_t* chunk = tsc_str_from_lit(data, len);
        if (client->response_event_emitted) {
            tsc_child_emit_one_value(client->response_event.emitter, "data", tsc_value_string(chunk));
        } else if (client->response_pending_data) {
            tsc_array_push_raw(client->response_pending_data, &chunk);
        }
    }
    return true;
}

static void tsc_http_client_finish_response(tsc_http_client_state_t* client) {
    if (!client || client->response_complete) return;
    client->response_complete = true;
    client->response_handled = true;
    tsc_http_timeout_context_dispose(client->timeout_context);
    if (!client->response_event_emitted) {
        client->response_end_pending = true;
        return;
    }
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(client->response_event.emitter, tsc_str_from_lit("end", 3), empty);
    tsc_http_client_finish_pool_lifecycle(client);
}

static bool tsc_http_client_process_response_body(tsc_http_client_state_t* client) {
    if (!client || !client->response_headers_parsed) return true;
    if (client->response_chunked) {
        for (;;) {
            if (!client->response_chunk_size_ready) {
                size_t line_end = tsc_http_find_crlf(client->response_input, client->response_input_len, client->response_cursor);
                if (line_end == SIZE_MAX) return true;
                size_t line_len = line_end - client->response_cursor;
                if (line_len == 0 || line_len >= 64) return false;
                char size_text[64] = { 0 };
                memcpy(size_text, client->response_input + client->response_cursor, line_len);
                char* extension = strchr(size_text, ';');
                if (extension) *extension = '\0';
                char* size_start = size_text;
                while (*size_start && isspace((unsigned char)*size_start)) size_start++;
                char* size_end = size_start + strlen(size_start);
                while (size_end > size_start && isspace((unsigned char)size_end[-1])) *--size_end = '\0';
                char* parsed_end = NULL;
                unsigned long long parsed = strtoull(size_start, &parsed_end, 16);
                if (*size_start == '\0' || parsed_end == size_start || *parsed_end != '\0' || parsed > TSC_HTTP_MAX_RESPONSE) return false;
                client->response_chunk_size = (size_t)parsed;
                client->response_cursor = line_end + 2;
                client->response_chunk_size_ready = true;
                if (client->response_chunk_size == 0) {
                    tsc_object_t* trailers = NULL;
                    size_t trailer_consumed = 0;
                    if (client->response_input_len - client->response_cursor >= 2 &&
                        client->response_input[client->response_cursor] == '\r' &&
                        client->response_input[client->response_cursor + 1] == '\n') {
                        trailers = tsc_object_new();
                        trailer_consumed = 2;
                    } else {
                        size_t trailer_end = tsc_http_find_header_end(
                            client->response_input + client->response_cursor,
                            client->response_input_len - client->response_cursor
                        );
                        if (trailer_end == SIZE_MAX) return true;
                        if (!tsc_http_parse_trailer_block(
                            client->response_input + client->response_cursor,
                            client->response_input_len - client->response_cursor,
                            &trailers,
                            &trailer_consumed
                        )) return false;
                    }
                    tsc_object_set(client->response_object, tsc_str_from_lit("trailers", 8), tsc_value_object(trailers));
                    client->response_cursor += trailer_consumed;
                    tsc_http_client_finish_response(client);
                    return true;
                }
            }
            size_t available = client->response_input_len - client->response_cursor;
            if (available < client->response_chunk_size) return true;
            if (!tsc_http_client_append_response_body(client, client->response_input + client->response_cursor, client->response_chunk_size)) return false;
            client->response_cursor += client->response_chunk_size;
            client->response_chunk_size = 0;
            if (client->response_input_len - client->response_cursor < 2) return true;
            if (client->response_input[client->response_cursor] != '\r' || client->response_input[client->response_cursor + 1] != '\n') return false;
            client->response_cursor += 2;
            client->response_chunk_size_ready = false;
        }
    }
    if (client->response_has_content_length) {
        size_t remaining = client->response_content_length - client->response_body_len;
        size_t available = client->response_input_len - client->response_cursor;
        size_t take = available < remaining ? available : remaining;
        if (take > 0 && !tsc_http_client_append_response_body(client, client->response_input + client->response_cursor, take)) return false;
        client->response_cursor += take;
        if (client->response_body_len == client->response_content_length) tsc_http_client_finish_response(client);
        return true;
    }
    if (client->response_input_len > client->response_cursor) {
        size_t available = client->response_input_len - client->response_cursor;
        if (!tsc_http_client_append_response_body(client, client->response_input + client->response_cursor, available)) return false;
        client->response_cursor += available;
    }
    return true;
}

static void tsc_http_client_emit_response(tsc_http_client_state_t* client) {
    if (!client || !client->response_object) return;
    tsc_array_t* response_args = tsc_array_new(sizeof(tsc_value_t), 1);
    tsc_array_push_value(response_args, client->response_event.value);
    (void)tsc_event_emitter_emit(client->event.emitter, tsc_str_from_lit("response", 8), response_args);
    client->response_event_emitted = true;
    for (size_t i = 0; client->response_pending_data && i < client->response_pending_data->len; i++) {
        tsc_str_t* chunk = TSC_ARR(tsc_str_t*, client->response_pending_data, i);
        if (chunk) tsc_child_emit_one_value(client->response_event.emitter, "data", tsc_value_string(chunk));
    }
    if (client->response_pending_data) client->response_pending_data->len = 0;
    if (client->response_end_pending) {
        client->response_end_pending = false;
        tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
        (void)tsc_event_emitter_emit(client->response_event.emitter, tsc_str_from_lit("end", 3), empty);
    }
    if (client->response_complete) tsc_http_client_finish_pool_lifecycle(client);
}

static tsc_value_t tsc_http_client_data(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client || client->response_handled || !args || args->len < 1) return tsc_value_undefined();
    const char* data = NULL;
    size_t len = 0;
    if (!tsc_http_value_bytes(TSC_ARR(tsc_value_t, args, 0), &data, &len)) return tsc_value_undefined();
    if (client->response_input_len + len > TSC_HTTP_MAX_RESPONSE) {
        client->response_handled = true;
        tsc_http_client_emit_error(client, "http.ClientRequest response exceeds the bounded limit");
        return tsc_value_undefined();
    }
    memcpy(client->response_input + client->response_input_len, data, len);
    client->response_input_len += len;
    client->response_input[client->response_input_len] = '\0';
    bool had_response_headers = client->response_headers_parsed;
    int parsed = had_response_headers ? 1 : tsc_http_client_parse_response_headers(client);
    if (parsed < 0) {
        client->response_handled = true;
        tsc_http_client_emit_error(client, "http.ClientRequest received an invalid HTTP response");
        return tsc_value_undefined();
    }
    if (client->response_headers_parsed && !tsc_http_client_process_response_body(client)) {
        client->response_handled = true;
        tsc_http_client_emit_error(client, "http.ClientRequest received an invalid HTTP response body");
    } else if (parsed > 0 && !had_response_headers) {
        tsc_http_client_emit_response(client);
    }
    return tsc_value_undefined();
}

static tsc_value_t tsc_http_client_end_read(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_http_client_state_t* client = (tsc_http_client_state_t*)env;
    if (!client) return tsc_value_undefined();
    if (client->response_handled) {
        tsc_http_client_close_unreusable_pool(client);
        return tsc_value_undefined();
    }
    bool had_response_headers = client->response_headers_parsed;
    int parsed = had_response_headers ? 1 : tsc_http_client_parse_response_headers(client);
    if (parsed < 0 || (!client->response_headers_parsed && parsed == 0)) {
        client->response_handled = true;
        tsc_http_client_emit_error(client, "http.ClientRequest received an invalid or incomplete HTTP response");
        return tsc_value_undefined();
    }
    if (!tsc_http_client_process_response_body(client)) {
        client->response_handled = true;
        tsc_http_client_emit_error(client, "http.ClientRequest received an invalid HTTP response body");
        return tsc_value_undefined();
    }
    if (!client->response_complete && client->response_headers_parsed && !client->response_chunked && !client->response_has_content_length) {
        tsc_http_client_finish_response(client);
    } else if (!client->response_complete) {
        client->response_handled = true;
        tsc_http_client_emit_error(client, "http.ClientRequest received an invalid or incomplete HTTP response");
    }
    if (parsed > 0 && !had_response_headers) tsc_http_client_emit_response(client);
    tsc_http_client_close_unreusable_pool(client);
    return tsc_value_undefined();
}

static void tsc_http_client_copy_headers(tsc_http_client_state_t* client, tsc_value_t options, tsc_str_t* auth) {
    client->headers_object = tsc_object_new();
    client->header_value_roots = NULL;
    client->header_value_root_len = 0;
    tsc_value_t headers = tsc_value_get_prop(options, tsc_str_from_lit("headers", 7));
    tsc_array_t* keys = tsc_value_is_object(headers) ? tsc_value_object_keys(headers) : NULL;
    bool add_auth = auth && (!tsc_value_is_object(headers) || !tsc_http_has_header(headers, "authorization"));
    size_t key_len = keys ? keys->len : 0;
    size_t root_capacity = key_len + (add_auth ? 1 : 0);
    if (root_capacity > 0) {
        client->header_value_roots = (void**)TSC_GC_MALLOC(tsc_alloc_size((size_t)(root_capacity), sizeof(void*)));
    }
    for (size_t i = 0; keys && i < keys->len; i++) {
        tsc_str_t* key = ((tsc_str_t**)keys->data)[i];
        tsc_value_t value = tsc_value_get_prop(headers, key);
        tsc_object_set(client->headers_object, key, value);
        if (client->header_value_roots && value_is_box(value)) {
            tsc_value_tag_t tag = value_tag(value);
            if (tag == TSC_VALUE_TAG_FUNCTION || tag == TSC_VALUE_TAG_STRING ||
                tag == TSC_VALUE_TAG_ARRAY || tag == TSC_VALUE_TAG_OBJECT) {
                client->header_value_roots[client->header_value_root_len++] = value_ptr(value);
            }
        }
    }
    if (add_auth) {
        tsc_str_t* encoded = str_from_base64_bytes((const uint8_t*)auth->data, auth->len);
        tsc_str_t* authorization = tsc_str_concat_n(2, tsc_str_from_lit("Basic ", 6), encoded);
        tsc_object_set(
            client->headers_object,
            tsc_str_from_lit("Authorization", 13),
            tsc_value_string(authorization)
        );
        if (client->header_value_roots) {
            client->header_value_roots[client->header_value_root_len++] = authorization;
        }
    }
}

static tsc_value_t tsc_http_request_internal(tsc_value_t options, tsc_value_t response_listener, bool force_get, bool tls) {
    if (!tsc_value_is_object(options)) {
        tsc_throw_str(tsc_str_from_cstr("http.request options must be an object"));
    }
    if (!tsc_value_is_undefined(response_listener) && !tsc_value_is_nullish(response_listener) && !tsc_value_is_callable(response_listener)) {
        tsc_throw_str(tsc_str_from_cstr("http.request response listener must be a function"));
    }
    tsc_object_t* options_object = (value_is_box(options) && value_tag(options) == TSC_VALUE_TAG_OBJECT)
        ? (tsc_object_t*)value_ptr(options)
        : NULL;
    if (!options_object) {
        tsc_throw_str(tsc_str_from_cstr("http.request options must be a plain object"));
    }
    void* response_listener_identity = tsc_value_is_callable(response_listener) ? value_ptr(response_listener) : NULL;
    tsc_value_t hostname_value = tsc_value_get_prop(options, tsc_str_from_lit("hostname", 8));
    if (tsc_value_is_undefined(hostname_value) || tsc_value_is_nullish(hostname_value)) {
        hostname_value = tsc_value_get_prop(options, tsc_str_from_lit("host", 4));
    }
    tsc_str_t* hostname = tsc_value_as_string(hostname_value);
    if (!hostname) hostname = tsc_str_from_lit("127.0.0.1", 9);
    tsc_value_t port_value = tsc_value_get_prop(options, tsc_str_from_lit("port", 4));
    double port = tsc_value_is_undefined(port_value) || tsc_value_is_nullish(port_value) ? (tls ? 443.0 : 80.0) : tsc_value_as_num(port_value);
    if (!tsc_value_number_is_finite(tsc_value_num(port)) || !tsc_value_number_is_integer(tsc_value_num(port)) || port < 1.0 || port > 65535.0) {
        tsc_throw_str(tsc_str_from_cstr("http.request port must be an integer from 1 to 65535"));
    }
    tsc_value_t path_value = tsc_value_get_prop(options, tsc_str_from_lit("path", 4));
    tsc_str_t* path = tsc_value_as_string(path_value);
    if (!path) path = tsc_str_from_lit("/", 1);
    tsc_value_t method_value = tsc_value_get_prop(options, tsc_str_from_lit("method", 6));
    tsc_str_t* method = force_get ? tsc_str_from_lit("GET", 3) : tsc_value_as_string(method_value);
    if (!method) method = tsc_str_from_lit("GET", 3);
    tsc_value_t reject_value = tsc_value_get_prop(options, tsc_str_from_lit("rejectUnauthorized", 18));
    bool reject_unauthorized = !tls || tsc_value_is_undefined(reject_value) || tsc_value_as_bool(reject_value);
    tsc_value_t servername_value = tsc_value_get_prop(options, tsc_str_from_lit("servername", 10));
    tsc_str_t* servername = tsc_value_as_string(servername_value);
    tsc_value_t auth_value = tsc_value_get_prop(options, tsc_str_from_lit("auth", 4));
    tsc_str_t* auth = tsc_value_is_nullish(auth_value) ? NULL : tsc_value_as_string(auth_value);
    tsc_value_t abort_signal = tsc_value_get_prop(options, tsc_str_from_lit("signal", 6));

    tsc_http_client_state_t* client = (tsc_http_client_state_t*)TSC_GC_MALLOC(sizeof(tsc_http_client_state_t));
    memset(client, 0, sizeof(*client));
    client->options_object = options_object;
    client->response_listener_identity = response_listener_identity;
    client->event.emitter = tsc_event_emitter_new();
    client->hostname = hostname;
    client->path = path;
    client->method = method;
    client->port = port;
    client->tls = tls;
    client->abort_signal = abort_signal;
    client->abort_signal_root = (value_is_box(abort_signal) && value_tag(abort_signal) == TSC_VALUE_TAG_OBJECT)
        ? value_ptr(abort_signal)
        : NULL;
    client->body = (char*)TSC_GC_MALLOC_ATOMIC(TSC_HTTP_MAX_REQUEST + 1);
    client->request_chunks = tsc_array_new(sizeof(tsc_str_t*), 4);
    client->response_input = (char*)TSC_GC_MALLOC_ATOMIC(TSC_HTTP_MAX_RESPONSE + 1);
    client->response_body = (char*)TSC_GC_MALLOC_ATOMIC(TSC_HTTP_MAX_RESPONSE + 1);
    client->response_pending_data = tsc_array_new(sizeof(tsc_str_t*), 4);
    client->request_trailers_object = tsc_object_new();
    tsc_http_client_copy_headers(client, tsc_value_object(client->options_object), auth);
    client->poolable =
        !tsc_http_header_value_contains(tsc_value_object(client->headers_object), "connection", "close");

    tsc_object_t* object = tsc_object_new();
    client->event.object = object;
    client->event.value = tsc_value_object(object);
    tsc_child_add_event_methods(object, &client->event);
    tsc_object_set(object, tsc_str_from_lit("headersSent", 11), tsc_value_bool(false));
    tsc_object_set(object, tsc_str_from_lit("aborted", 7), tsc_value_bool(false));
    tsc_object_set(object, tsc_str_from_lit("setHeader", 9), tsc_value_function_generic_named(tsc_http_client_set_header, client, 2.0, tsc_str_from_lit("setHeader", 9)));
    tsc_object_set(object, tsc_str_from_lit("getHeader", 9), tsc_value_function_generic_named(tsc_http_client_get_header, client, 1.0, tsc_str_from_lit("getHeader", 9)));
    tsc_object_set(object, tsc_str_from_lit("hasHeader", 9), tsc_value_function_generic_named(tsc_http_client_has_header, client, 1.0, tsc_str_from_lit("hasHeader", 9)));
    tsc_object_set(object, tsc_str_from_lit("removeHeader", 12), tsc_value_function_generic_named(tsc_http_client_remove_header, client, 1.0, tsc_str_from_lit("removeHeader", 12)));
    tsc_object_set(object, tsc_str_from_lit("addTrailers", 11), tsc_value_function_generic_named(tsc_http_client_add_trailers, client, 1.0, tsc_str_from_lit("addTrailers", 11)));
    tsc_object_set(object, tsc_str_from_lit("write", 5), tsc_value_function_generic_named(tsc_http_client_write, client, 1.0, tsc_str_from_lit("write", 5)));
    tsc_object_set(object, tsc_str_from_lit("end", 3), tsc_value_function_generic_named(tsc_http_client_end, client, 0.0, tsc_str_from_lit("end", 3)));
    tsc_object_set(object, tsc_str_from_lit("destroy", 7), tsc_value_function_generic_named(tsc_http_client_destroy, client, 0.0, tsc_str_from_lit("destroy", 7)));
    tsc_object_set(object, tsc_str_from_lit("abort", 5), tsc_value_function_generic_named(tsc_http_client_abort_request, client, 0.0, tsc_str_from_lit("abort", 5)));
    if (client->response_listener_identity) {
        tsc_value_t rooted_response_listener = value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)client->response_listener_identity);
        tsc_object_set(object, tsc_str_from_lit("__httpResponseListener", 22), rooted_response_listener);
        tsc_net_register_listener(&client->event, "response", rooted_response_listener, true);
    }
    tsc_http_client_pool_entry_t* pooled_entry =
        tsc_http_client_pool_acquire(hostname, port, tls, reject_unauthorized, servername);
    if (pooled_entry) {
        pooled_entry->active = client;
        client->pool_entry = pooled_entry;
        client->socket = pooled_entry->socket;
        client->socket_object = pooled_entry->socket_object;
        client->native_socket = pooled_entry->native_socket;
    } else {
        tsc_value_t connect_listener = tsc_value_function_generic_named(tsc_http_client_connect, client, 0.0, tsc_str_from_lit("httpClientConnect", 17));
        client->socket = tls
            ? tsc_net_tls_connect_internal(port, hostname, reject_unauthorized, servername, connect_listener, &client->native_socket)
            : tsc_net_connect_internal(port, hostname, AF_UNSPEC, NULL, 0.0, false, 0.0, false, tsc_value_undefined(), NULL, connect_listener, &client->native_socket);
        if (client->poolable) {
            client->pool_entry = tsc_http_client_pool_create(client, hostname, port, tls, reject_unauthorized, servername);
        }
    }
    client->socket_object = (value_is_box(client->socket) && value_tag(client->socket) == TSC_VALUE_TAG_OBJECT)
        ? (tsc_object_t*)value_ptr(client->socket)
        : NULL;
    tsc_value_t socket = tsc_http_client_socket_value(client);
    client->timeout_context = tsc_http_timeout_context_new(&client->event, socket, "httpClientTimeout", "http.ClientRequest.setTimeout");
    tsc_object_set(object, tsc_str_from_lit("setTimeout", 10), tsc_value_function_generic_named(tsc_http_message_set_timeout, client->timeout_context, 1.0, tsc_str_from_lit("setTimeout", 10)));
    tsc_object_set(object, tsc_str_from_lit("setNoDelay", 10), tsc_value_function_generic_named(tsc_http_client_set_no_delay, client, 0.0, tsc_str_from_lit("setNoDelay", 10)));
    tsc_object_set(object, tsc_str_from_lit("setSocketKeepAlive", 18), tsc_value_function_generic_named(tsc_http_client_set_socket_keep_alive, client, 0.0, tsc_str_from_lit("setSocketKeepAlive", 18)));
    client->data_listener = tsc_http_attach_socket_listener(socket, "data", tsc_http_client_data, client, 1.0, "httpClientData");
    client->end_listener = tsc_http_attach_socket_listener(socket, "end", tsc_http_client_end_read, client, 0.0, "httpClientEnd");
    tsc_http_sync_writable_props(&client->event, socket);
    client->drain_listener = tsc_http_attach_socket_listener(socket, "drain", tsc_http_client_drain, client, 0.0, "httpClientDrain");
    if (force_get) {
        tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
        (void)tsc_http_client_end(client, client->event.value, empty);
    }
    if (!tsc_value_is_nullish(abort_signal)) {
        tsc_abort_signal_add_callback(abort_signal, tsc_http_client_abort, client);
    }
    return client->event.value;
}

tsc_value_t tsc_http_request(tsc_value_t options, tsc_value_t response_listener) {
    return tsc_http_request_internal(options, response_listener, false, false);
}

tsc_value_t tsc_http_get(tsc_value_t options, tsc_value_t response_listener) {
    return tsc_http_request_internal(options, response_listener, true, false);
}

tsc_value_t tsc_https_request(tsc_value_t options, tsc_value_t response_listener) {
    return tsc_http_request_internal(options, response_listener, false, true);
}

tsc_value_t tsc_https_get(tsc_value_t options, tsc_value_t response_listener) {
    return tsc_http_request_internal(options, response_listener, true, true);
}

double tsc_event_emitter_get_default_max_listeners(void) {
    return g_event_emitter_default_max_listeners;
}

void tsc_event_emitter_set_default_max_listeners(double n) {
    if (isnan(n) || n < 0.0) {
        tsc_throw_str(tsc_str_from_cstr("EventEmitter.defaultMaxListeners: invalid listener count"));
        return;
    }
    g_event_emitter_default_max_listeners = n;
}

void tsc_event_emitter_pause(tsc_event_emitter_t* ee) {
    if (ee) ee->paused = true;
}

void tsc_event_emitter_resume(tsc_event_emitter_t* ee) {
    if (ee) ee->paused = false;
}

bool tsc_event_emitter_is_paused(const tsc_event_emitter_t* ee) {
    return ee ? ee->paused : false;
}

bool tsc_event_emitter_emit(tsc_event_emitter_t* ee, const tsc_str_t* event, tsc_array_t* args) {
    if (!ee || !event) return false;
    bool called = false;
    for (size_t i = 0; i < ee->len; ) {
        tsc_event_listener_t listener = ee->listeners[i];
        if (!tsc_str_eq(listener.event, event)) {
            i++;
            continue;
        }
        called = true;
        if (listener.once) {
            for (size_t j = i + 1; j < ee->len; j++) ee->listeners[j - 1] = ee->listeners[j];
            ee->len--;
            listener.fn(listener.env, ee, args);
        } else {
            listener.fn(listener.env, ee, args);
            i++;
        }
    }
    if (!called && str_lit_eq(event, "error")) {
        tsc_str_t* message = tsc_str_from_cstr("Unhandled error event");
        if (args && args->len > 0) {
            message = tsc_value_to_string(TSC_ARR(tsc_value_t, args, 0));
        }
        tsc_throw_str(message);
    }
    return called;
}

double tsc_event_emitter_listener_count(const tsc_event_emitter_t* ee, const tsc_str_t* event) {
    if (!ee || !event) return 0.0;
    size_t count = 0;
    for (size_t i = 0; i < ee->len; i++) {
        if (tsc_str_eq(ee->listeners[i].event, event)) count++;
    }
    return (double)count;
}

double tsc_event_emitter_listener_count_identity(const tsc_event_emitter_t* ee, const tsc_str_t* event, void* identity) {
    if (!ee || !event || !identity) return 0.0;
    size_t count = 0;
    for (size_t i = 0; i < ee->len; i++) {
        if (tsc_str_eq(ee->listeners[i].event, event) && ee->listeners[i].identity == identity) count++;
    }
    return (double)count;
}

tsc_array_t* tsc_event_emitter_listeners(const tsc_event_emitter_t* ee, const tsc_str_t* event) {
    tsc_array_t* listeners = tsc_array_new(sizeof(tsc_value_t), ee ? ee->len : 0);
    if (!ee || !event) return listeners;
    for (size_t i = 0; i < ee->len; i++) {
        if (!tsc_str_eq(ee->listeners[i].event, event)) continue;
        tsc_value_t listener = value_event_listener_identity(ee->listeners[i].fn, ee->listeners[i].env, ee->listeners[i].identity);
        tsc_array_push_raw(listeners, &listener);
    }
    return listeners;
}

tsc_array_t* tsc_event_emitter_raw_listeners(const tsc_event_emitter_t* ee, const tsc_str_t* event) {
    tsc_array_t* listeners = tsc_array_new(sizeof(tsc_value_t), ee ? ee->len : 0);
    if (!ee || !event) return listeners;
    for (size_t i = 0; i < ee->len; i++) {
        if (!tsc_str_eq(ee->listeners[i].event, event)) continue;
        tsc_value_t listener = value_event_raw_listener_identity(ee->listeners[i].fn, ee->listeners[i].env, ee->listeners[i].identity, ee->listeners[i].order, ee->listeners[i].once);
        tsc_array_push_raw(listeners, &listener);
    }
    return listeners;
}

tsc_array_t* tsc_event_emitter_event_names(const tsc_event_emitter_t* ee) {
    tsc_array_t* names = tsc_array_new(sizeof(tsc_str_t*), ee ? ee->len : 0);
    if (!ee) return names;
    for (size_t i = 0; i < ee->len; i++) {
        bool seen = false;
        for (size_t j = 0; j < i; j++) {
            if (tsc_str_eq(ee->listeners[j].event, ee->listeners[i].event)) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            tsc_str_t* event = ee->listeners[i].event;
            tsc_array_push_raw(names, &event);
        }
    }
    return names;
}

void tsc_event_emitter_set_max_listeners(tsc_event_emitter_t* ee, double n) {
    if (!ee) return;
    if (isnan(n) || n < 0.0) {
        tsc_throw_str(tsc_str_from_cstr("EventEmitter.setMaxListeners: invalid listener count"));
        return;
    }
    ee->max_listeners = n;
    ee->has_own_max_listeners = true;
}

double tsc_event_emitter_get_max_listeners(const tsc_event_emitter_t* ee) {
    return ee ? (ee->has_own_max_listeners ? ee->max_listeners : g_event_emitter_default_max_listeners) : 0.0;
}

tsc_event_t* tsc_event_new(tsc_str_t* type, bool cancelable) {
    tsc_event_t* event = (tsc_event_t*)TSC_GC_MALLOC(sizeof(tsc_event_t));
    event->object_owner = (tsc_native_object_owner_t){0};
    event->type = type ? type : tsc_str_from_lit("", 0);
    event->target = NULL;
    event->current_target = NULL;
    event->default_prevented = false;
    event->cancelable = cancelable;
    event->in_passive_listener = false;
    event->dispatching = false;
    return event;
}

tsc_str_t* tsc_event_type(const tsc_event_t* event) {
    return event && event->type ? event->type : tsc_str_from_lit("", 0);
}

tsc_event_target_t* tsc_event_target(const tsc_event_t* event) {
    return event ? event->target : NULL;
}

tsc_event_target_t* tsc_event_current_target(const tsc_event_t* event) {
    return event ? event->current_target : NULL;
}

bool tsc_event_default_prevented(const tsc_event_t* event) {
    return event ? event->default_prevented : false;
}

bool tsc_event_cancelable(const tsc_event_t* event) {
    return event ? event->cancelable : false;
}

void tsc_event_prevent_default(tsc_event_t* event) {
    if (event && event->cancelable && !event->in_passive_listener) event->default_prevented = true;
}

tsc_event_target_t* tsc_event_target_new(void) {
    tsc_event_target_t* target = TSC_GC_MALLOC(sizeof(*target));
    memset(target, 0, sizeof(*target));
    return target;
}

static void event_target_remove_record(tsc_event_target_t* target, tsc_dom_event_listener_t* record) {
    tsc_dom_event_listener_t* previous = NULL;
    for (tsc_dom_event_listener_t* item = target->listeners; item; item = item->next) {
        if (item != record) { previous = item; continue; }
        item->removed = true;
        if (previous) previous->next = item->next; else target->listeners = item->next;
        if (target->tail == item) target->tail = previous;
        return;
    }
}

void tsc_event_target_add(tsc_event_target_t* target, tsc_str_t* type, tsc_event_target_listener_fn_t fn, void* env, tsc_value_t identity, bool once, bool capture, bool passive) {
    if (!target || !type || !fn) return;
    for (tsc_dom_event_listener_t* item = target->listeners; item; item = item->next)
        if (tsc_str_eq(item->type, type) && item->fn == fn && tsc_value_eq(item->identity, identity) && item->capture == capture) return;
    tsc_dom_event_listener_t* item = TSC_GC_MALLOC(sizeof(*item));
    *item = (tsc_dom_event_listener_t){ .type=type, .fn=fn, .env=env, .identity=identity, .identity_root=tsc_value_gc_root(identity),
        .once=once, .capture=capture, .passive=passive };
    if (target->tail) target->tail->next = item; else target->listeners = item;
    target->tail = item;
}

void tsc_event_target_remove(tsc_event_target_t* target, const tsc_str_t* type, tsc_event_target_listener_fn_t fn, tsc_value_t identity, bool capture) {
    if (!target || !type || !fn) return;
    for (tsc_dom_event_listener_t* item = target->listeners; item; item = item->next)
        if (tsc_str_eq(item->type, type) && item->fn == fn && tsc_value_eq(item->identity, identity) && item->capture == capture) {
            event_target_remove_record(target, item); return;
        }
}

bool tsc_event_target_dispatch(tsc_event_target_t* target, tsc_event_t* event) {
    if (!target || !event) return true;
    if (event->dispatching) tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("Event is already being dispatched"));
    event->target = target;
    event->current_target = target;
    event->dispatching = true;
    TSC_TRY_FRAME(frame); tsc_try_push(&frame);
    if (setjmp(frame.jb)) {
        tsc_try_pop();
        event->current_target = NULL; event->dispatching = false; event->in_passive_listener = false;
        tsc_rethrow();
    }
    for (tsc_dom_event_listener_t* item = target->listeners; item;) {
        tsc_dom_event_listener_t* next = item->next;
        if (!item->removed && tsc_str_eq(item->type, event->type)) {
            if (item->once) event_target_remove_record(target, item);
            event->in_passive_listener = item->passive;
            item->fn(item->env, target, event);
            event->in_passive_listener = false;
        }
        item = next;
    }
    tsc_try_pop();
    event->current_target = NULL; event->dispatching = false;
    return !(event->cancelable && event->default_prevented);
}

tsc_value_t value_accessor_getter_identity(tsc_accessor_getter_t getter, void* env) {
    if (!getter) return tsc_value_undefined();
    if (getter == tsc_value_dynamic_accessor_getter && env) return *(tsc_value_t*)env;
    tsc_realm_t* realm = tsc_realm_current();
    tsc_parse_unit_t* unit = tsc_parse_unit_current();
    tsc_environment_t* environment = tsc_environment_current();
    tsc_function_identity_key_t key = { .kind = TSC_FUNCTION_IDENTITY_GETTER,
        .realm = realm, .parse_unit = unit, .lexical_environment = environment, .code = (uintptr_t)getter, .env = env };
    tsc_function_identity_t* cached = tsc_function_identity_lookup(&key);
    if (cached) return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)cached);
    tsc_function_identity_t* entry = (tsc_function_identity_t*)TSC_GC_MALLOC(sizeof(tsc_function_identity_t));
    entry->kind = TSC_FUNCTION_IDENTITY_GETTER;
    entry->realm = realm;
    entry->parse_unit = unit;
    entry->lexical_environment = environment;
    entry->extensible = true;
    entry->func_prototype_writable = true;
    tsc_function_identity_set_prototype(entry, tsc_function_default_prototype());
    tsc_function_identity_set_own_prototype(entry, tsc_value_undefined());
    entry->construct = NULL;
    tsc_function_init_metadata(entry, 0.0, tsc_str_from_lit("", 0));
    entry->code.getter = getter;
    entry->env = env;
    entry = tsc_function_identity_register(entry);
    return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)entry);
}

tsc_value_t value_accessor_setter_identity(tsc_accessor_setter_t setter, void* env) {
    if (!setter) return tsc_value_undefined();
    if (setter == tsc_value_dynamic_accessor_setter && env) return *(tsc_value_t*)env;
    tsc_realm_t* realm = tsc_realm_current();
    tsc_parse_unit_t* unit = tsc_parse_unit_current();
    tsc_environment_t* environment = tsc_environment_current();
    tsc_function_identity_key_t key = { .kind = TSC_FUNCTION_IDENTITY_SETTER,
        .realm = realm, .parse_unit = unit, .lexical_environment = environment, .code = (uintptr_t)setter, .env = env };
    tsc_function_identity_t* cached = tsc_function_identity_lookup(&key);
    if (cached) return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)cached);
    tsc_function_identity_t* entry = (tsc_function_identity_t*)TSC_GC_MALLOC(sizeof(tsc_function_identity_t));
    entry->kind = TSC_FUNCTION_IDENTITY_SETTER;
    entry->realm = realm;
    entry->parse_unit = unit;
    entry->lexical_environment = environment;
    entry->extensible = true;
    entry->func_prototype_writable = true;
    tsc_function_identity_set_prototype(entry, tsc_function_default_prototype());
    tsc_function_identity_set_own_prototype(entry, tsc_value_undefined());
    entry->construct = NULL;
    tsc_function_init_metadata(entry, 1.0, tsc_str_from_lit("", 0));
    entry->code.setter = setter;
    entry->env = env;
    entry = tsc_function_identity_register(entry);
    return value_box(TSC_VALUE_TAG_FUNCTION, (uintptr_t)entry);
}

double value_as_num(tsc_value_t v) {
    double n;
    memcpy(&n, &v, sizeof n);
    return n;
}

bool tsc_value_is_truthy(tsc_value_t v) {
    if (tsc_value_is_html_dda(v)) return false;
    if (!value_is_box(v)) {
        double n = value_as_num(v);
        return n != 0.0 && !isnan(n);
    }
    switch (value_tag(v)) {
        case TSC_VALUE_TAG_UNDEFINED:
        case TSC_VALUE_TAG_NULL:
        case TSC_VALUE_TAG_FALSE:
            return false;
        case TSC_VALUE_TAG_STRING: {
            tsc_str_t* s = (tsc_str_t*)value_ptr(v);
            return s && s->len > 0;
        }
        case TSC_VALUE_TAG_BIGINT:
            return mpz_sgn(((const tsc_bigint_t*)value_ptr(v))->value) != 0;
        default:
            return true;
    }
}

bool tsc_value_number_is_integer(tsc_value_t v) {
    if (value_is_box(v)) return false;
    double n = value_as_num(v);
    return !isnan(n) && !isinf(n) && n == floor(n);
}

bool tsc_value_number_is_finite(tsc_value_t v) {
    return !value_is_box(v) && isfinite(value_as_num(v));
}

bool tsc_value_number_is_nan(tsc_value_t v) {
    return !value_is_box(v) && isnan(value_as_num(v));
}

bool tsc_value_number_is_safe_integer(tsc_value_t v) {
    if (value_is_box(v)) return false;
    double n = value_as_num(v);
    return !isnan(n) && !isinf(n) && n == floor(n) && fabs(n) <= 9007199254740991.0;
}

double tsc_value_as_num(tsc_value_t v) {
    if (!value_is_box(v)) return value_as_num(v);
    if (value_tag(v) == TSC_VALUE_TAG_TRUE) return 1.0;
    if (value_tag(v) == TSC_VALUE_TAG_FALSE || value_tag(v) == TSC_VALUE_TAG_NULL) return 0.0;
    if (value_tag(v) == TSC_VALUE_TAG_STRING) {
        return tsc_string_to_number((const tsc_str_t*)value_ptr(v));
    }
    if (value_tag(v) == TSC_VALUE_TAG_BIGINT) {
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("Cannot convert a BigInt value to a number"));
    }
    if (value_tag(v) == TSC_VALUE_TAG_SYMBOL) {
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("Cannot convert a Symbol value to a number"));
    }
    if (value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        const tsc_object_t* object = (const tsc_object_t*)value_ptr(v);
        if (object && object->has_primitive_value) {
            return tsc_value_as_num(object->primitive_value);
        }
    }
    return NAN;
}

bool tsc_value_as_bool(tsc_value_t v) {
    if (value_is_box(v)) {
        if (value_tag(v) == TSC_VALUE_TAG_TRUE) return true;
        if (value_tag(v) == TSC_VALUE_TAG_FALSE) return false;
    }
    return tsc_value_is_truthy(v);
}

tsc_str_t* tsc_value_as_string(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_STRING) {
        return (tsc_str_t*)value_ptr(v);
    }
    return tsc_value_to_string(v);
}

tsc_bigint_t* tsc_value_as_bigint(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_BIGINT) {
        return (tsc_bigint_t*)value_ptr(v);
    }
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("value is not a BigInt"));
}

tsc_symbol_t* tsc_value_as_symbol(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_SYMBOL) {
        return (tsc_symbol_t*)value_ptr(v);
    }
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("value is not a Symbol"));
}

tsc_array_t* tsc_value_as_array(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_ARRAY) {
        return (tsc_array_t*)value_ptr(v);
    }
    if (tsc_value_is_nullish(v)) return NULL;
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("value is not an Array"));
}

tsc_map_t* tsc_value_as_map(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_map) return (tsc_map_t*)object->class_ptr;
    }
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("value is not a Map"));
    return NULL;
}

tsc_set_t* tsc_value_as_set(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_set) return (tsc_set_t*)object->class_ptr;
    }
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("value is not a Set"));
    return NULL;
}

tsc_date_t* tsc_value_as_date(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_date) return (tsc_date_t*)object->class_ptr;
    }
    tsc_throw_str(tsc_str_from_cstr("value is not a Date"));
    return NULL;
}

tsc_regexp_t* tsc_value_as_regexp(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_regexp) return (tsc_regexp_t*)object->class_ptr;
    }
    tsc_throw_str(tsc_str_from_cstr("value is not a RegExp"));
    return NULL;
}

tsc_error_t* tsc_value_as_error(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_error) return (tsc_error_t*)object->class_ptr;
    }
    tsc_throw_str(tsc_str_from_cstr("value is not an Error"));
    return NULL;
}

tsc_buffer_t* tsc_fs_data_buffer(tsc_value_t data,const tsc_str_t* encoding) {
    void* volatile root=tsc_value_gc_root(data);
    if(value_is_box(data)&&value_tag(data)==TSC_VALUE_TAG_STRING) {
        tsc_buffer_t* result=tsc_buffer_from_str(value_ptr(data),encoding);(void)root;return result;
    }
    return tsc_value_as_buffer(data);
}

tsc_buffer_t* tsc_value_as_buffer(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_buffer) return (tsc_buffer_t*)object->class_ptr;
    }
    tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("value is not a Buffer"));
    return NULL;
}

tsc_url_t* tsc_value_as_url(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_url) return (tsc_url_t*)object->class_ptr;
    }
    tsc_throw_str(tsc_str_from_cstr("value is not a URL"));
    return NULL;
}

tsc_url_search_params_t* tsc_value_as_url_search_params(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_url_search_params) {
            return (tsc_url_search_params_t*)object->class_ptr;
        }
    }
    tsc_throw_str(tsc_str_from_cstr("value is not a URLSearchParams"));
    return NULL;
}

tsc_array_buffer_t* tsc_value_as_array_buffer(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_array_buffer) return (tsc_array_buffer_t*)object->class_ptr;
    }
    tsc_throw_str(tsc_str_from_cstr("value is not an ArrayBuffer"));
    return NULL;
}

tsc_data_view_t* tsc_value_as_data_view(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_data_view) return (tsc_data_view_t*)object->class_ptr;
    }
    tsc_throw_str(tsc_str_from_cstr("value is not a DataView"));
    return NULL;
}

tsc_text_encoder_t* tsc_value_as_text_encoder(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_text_encoder) return (tsc_text_encoder_t*)object->class_ptr;
    }
    tsc_throw_str(tsc_str_from_cstr("value is not a TextEncoder"));
    return NULL;
}

tsc_text_decoder_t* tsc_value_as_text_decoder(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_OBJECT) {
        tsc_object_t* object = (tsc_object_t*)value_ptr(v);
        if (object && object->is_text_decoder) return (tsc_text_decoder_t*)object->class_ptr;
    }
    tsc_throw_str(tsc_str_from_cstr("value is not a TextDecoder"));
    return NULL;
}

tsc_str_t* tsc_value_typeof(tsc_value_t v) {
    if (tsc_value_is_html_dda(v)) return tsc_str_from_lit("undefined", 9);
    if (!value_is_box(v)) return tsc_str_from_lit("number", 6);
    switch (value_tag(v)) {
        case TSC_VALUE_TAG_FUNCTION: return tsc_str_from_lit("function", 8);
        case TSC_VALUE_TAG_UNDEFINED: return tsc_str_from_lit("undefined", 9);
        case TSC_VALUE_TAG_NULL: return tsc_str_from_lit("object", 6);
        case TSC_VALUE_TAG_FALSE:
        case TSC_VALUE_TAG_TRUE: return tsc_str_from_lit("boolean", 7);
        case TSC_VALUE_TAG_STRING: return tsc_str_from_lit("string", 6);
        case TSC_VALUE_TAG_BIGINT: return tsc_str_from_lit("bigint", 6);
        case TSC_VALUE_TAG_SYMBOL: return tsc_str_from_lit("symbol", 6);
        case TSC_VALUE_TAG_ARRAY:
            return tsc_str_from_lit("object", 6);
        case TSC_VALUE_TAG_OBJECT: {
            if (tsc_proxy_trap_is_callable(v)) {
                return tsc_str_from_lit("function", 8);
            }
            return tsc_str_from_lit("object", 6);
        }
    }
    return tsc_str_from_lit("undefined", 9);
}

tsc_str_t* tsc_value_to_string(tsc_value_t v) {
    if (tsc_value_is_object(v)) return tsc_value_to_string_coercion(v);
    if (!value_is_box(v)) return tsc_str_from_num(value_as_num(v));
    switch (value_tag(v)) {
        case TSC_VALUE_TAG_UNDEFINED: return tsc_str_from_lit("undefined", 9);
        case TSC_VALUE_TAG_NULL: return tsc_str_from_lit("null", 4);
        case TSC_VALUE_TAG_FALSE: return tsc_str_from_lit("false", 5);
        case TSC_VALUE_TAG_TRUE: return tsc_str_from_lit("true", 4);
        case TSC_VALUE_TAG_STRING: return (tsc_str_t*)value_ptr(v);
        case TSC_VALUE_TAG_BIGINT:
            return tsc_bigint_to_string((const tsc_bigint_t*)value_ptr(v), 10.0);
        case TSC_VALUE_TAG_SYMBOL:
            tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("Cannot convert a Symbol value to a string"));
        case TSC_VALUE_TAG_ARRAY: {
            tsc_value_t joined = tsc_value_method_join(v, tsc_value_undefined());
            return tsc_value_as_string(joined);
        }
        case TSC_VALUE_TAG_OBJECT: {
            tsc_object_t* o = (tsc_object_t*)value_ptr(v);
            if (o && o->is_proxy && tsc_proxy_chain_has_revoked(v)) {
                tsc_throw_str(tsc_str_from_cstr("Cannot perform 'get' on a proxy that has been revoked"));
            }
            if (tsc_proxy_trap_is_callable(v)) {
                return tsc_str_from_lit("[function]", 10);
            }
            if (o && o->has_primitive_value) {
                return tsc_value_to_string(o->primitive_value);
            }
            if (o && o->is_error) {
                return tsc_error_to_string((const tsc_error_t*)o->class_ptr);
            }
            if (o && o->is_buffer) {
                return tsc_buffer_to_string((const tsc_buffer_t*)o->class_ptr, tsc_str_from_lit("utf8", 4));
            }
            return tsc_str_from_lit("[object Object]", 15);
        }
    }
    return tsc_str_from_lit("undefined", 9);
}

tsc_str_t* tsc_value_to_explicit_string(tsc_value_t v) {
    if (value_is_box(v) && value_tag(v) == TSC_VALUE_TAG_SYMBOL) {
        return tsc_symbol_to_string((const tsc_symbol_t*)value_ptr(v));
    }
    return tsc_value_to_string(v);
}

/* ---------------- console ---------------- */

void console_write_str(FILE* f, const tsc_str_t* s) {
    if (s && s->len > 0) fwrite(s->data, 1, s->len, f);
}

static tsc_str_t* console_number(double value) {
    return value == 0 && signbit(value) ? tsc_str_from_lit("-0",2) : tsc_str_from_num(value);
}
typedef struct console_inspect_frame {
    tsc_value_t value;
    void* root;
    void* descriptor_root;
    struct console_inspect_frame* parent;
    tsc_array_t* keys;
    size_t next, written;
    int depth;
    bool array, error, opened;
} console_inspect_frame_t;
static void console_inspect_append(tsc_jsonbuf_t* output,const char* text) {
    tsc_jsonbuf_append(output,text,strlen(text));
}
/* Node util.inspect string quoting (strEscape) over WTF-8 storage: quote
 * selection avoids escaping where possible; C0/C1 controls and lone
 * surrogates are escaped so the rendering is unambiguous. */
static bool console_inspect_contains(const tsc_str_t* text,const char* needle,size_t length) {
    for(size_t index=0;text&&index+length<=text->len;++index)
        if(memcmp(text->data+index,needle,length)==0)return true;
    return false;
}
static void console_inspect_quote(tsc_jsonbuf_t* output,tsc_str_t* text) {
    char quote='\'';
    if(console_inspect_contains(text,"'",1)) {
        if(!console_inspect_contains(text,"\"",1))quote='"';
        else if(!console_inspect_contains(text,"`",1)&&!console_inspect_contains(text,"${",2))quote='`';
    }
    tsc_jsonbuf_byte(output,quote);
    for(size_t index=0;text&&index<text->len;++index) {
        unsigned char byte=(unsigned char)text->data[index];
        char escape[8];
        if(byte<0x20||byte==0x7f) {
            const char* named=byte=='\b'?"\\b":byte=='\t'?"\\t":byte=='\n'?"\\n":byte=='\f'?"\\f":byte=='\r'?"\\r":NULL;
            if(named)console_inspect_append(output,named);
            else{snprintf(escape,sizeof escape,"\\x%02X",byte);console_inspect_append(output,escape);}
        } else if(byte==(unsigned char)quote||byte=='\\') {
            tsc_jsonbuf_byte(output,'\\');tsc_jsonbuf_byte(output,byte);
        } else if(byte==0xC2&&index+1<text->len&&(unsigned char)text->data[index+1]<=0x9F) {
            snprintf(escape,sizeof escape,"\\x%02X",(unsigned char)text->data[++index]);
            console_inspect_append(output,escape);
        } else if(byte==0xED&&index+2<text->len&&(unsigned char)text->data[index+1]>=0xA0) {
            unsigned unit=0xD000u|(((unsigned char)text->data[index+1]&0x3Fu)<<6)|((unsigned char)text->data[index+2]&0x3Fu);
            snprintf(escape,sizeof escape,"\\u%04x",unit);console_inspect_append(output,escape);index+=2;
        } else tsc_jsonbuf_byte(output,byte);
    }
    tsc_jsonbuf_byte(output,quote);
}
/* An explicit descriptor worklist keeps container traversal independent of
 * source shape. Accessors are displayed without invoking user code. */
static tsc_str_t* console_inspect(tsc_value_t value,bool hidden,int depth) {
    tsc_jsonbuf_t output;tsc_jsonbuf_init(&output);
    console_inspect_frame_t* frame=TSC_GC_MALLOC(sizeof(*frame));
    memset(frame,0,sizeof(*frame));frame->value=value;frame->root=tsc_value_gc_root(value);frame->depth=depth;
    while(frame) {
        if(!frame->opened) {
            frame->array=tsc_value_is_array(frame->value);
            bool object=tsc_value_is_object(frame->value)&&value_tag(frame->value)!=TSC_VALUE_TAG_FUNCTION;
            if(!frame->array&&!object) {
                if(value_is_box(frame->value)&&value_tag(frame->value)==TSC_VALUE_TAG_STRING)
                    console_inspect_quote(&output,value_ptr(frame->value));
                else if(value_is_box(frame->value)&&value_tag(frame->value)==TSC_VALUE_TAG_FUNCTION) {
                    tsc_str_t* name=tsc_value_to_string(tsc_value_get_prop(frame->value,tsc_str_from_lit("name",4)));
                    console_inspect_append(&output,"[Function");
                    if(name&&name->len){console_inspect_append(&output,": ");tsc_jsonbuf_append(&output,name->data,name->len);}
                    else console_inspect_append(&output," (anonymous)");
                    tsc_jsonbuf_byte(&output,']');
                } else {
                    tsc_str_t* text=!value_is_box(frame->value)?console_number(tsc_value_to_number(frame->value)):tsc_value_to_explicit_string(frame->value);
                    if(text)tsc_jsonbuf_append(&output,text->data,text->len);
                    if(value_is_box(frame->value)&&value_tag(frame->value)==TSC_VALUE_TAG_BIGINT)tsc_jsonbuf_byte(&output,'n');
                }
                frame=frame->parent;continue;
            }
            bool circular=false;
            for(console_inspect_frame_t* ancestor=frame->parent;ancestor;ancestor=ancestor->parent)
                if(ancestor->value==frame->value){circular=true;break;}
            if(circular||frame->depth<0) {
                console_inspect_append(&output,circular?"[Circular]":frame->array?"[Array]":"[Object]");
                frame=frame->parent;continue;
            }
            tsc_object_t* owner=object&&value_tag(frame->value)==TSC_VALUE_TAG_OBJECT?value_ptr(frame->value):NULL;
            // Primitive wrapper objects render their [[PrimitiveData]] the
            // way util.inspect does: [Number: 5], [String: 'ab'], ...
            if(owner&&!owner->is_proxy&&owner->has_primitive_value) {
                static const char* const kinds[]={NULL,"Boolean","Number","String","BigInt","Symbol"};
                tsc_value_t inner=owner->primitive_value;
                const char* kind=owner->primitive_kind<sizeof kinds/sizeof kinds[0]?kinds[owner->primitive_kind]:NULL;
                if(kind) {
                    console_inspect_append(&output,"[");console_inspect_append(&output,kind);console_inspect_append(&output,": ");
                    if(value_is_box(inner)&&value_tag(inner)==TSC_VALUE_TAG_STRING)console_inspect_quote(&output,value_ptr(inner));
                    else {
                        tsc_str_t* text=!value_is_box(inner)?console_number(tsc_value_to_number(inner)):tsc_value_to_explicit_string(inner);
                        if(text)tsc_jsonbuf_append(&output,text->data,text->len);
                        if(value_is_box(inner)&&value_tag(inner)==TSC_VALUE_TAG_BIGINT)tsc_jsonbuf_byte(&output,'n');
                    }
                    tsc_jsonbuf_byte(&output,']');
                    frame=frame->parent;continue;
                }
            }
            tsc_error_t* error=owner&&owner->is_error?owner->class_ptr:NULL;
            // A headed object prints its header, then braces only when visible
            // own properties follow: errors and, as util.inspect does, RegExp
            // objects rendered from [[OriginalSource]]/[[OriginalFlags]].
            frame->error=error!=NULL;
            if(error) {
                tsc_str_t* text=tsc_error_diagnostic_string(error);
                if(text)tsc_jsonbuf_append(&output,text->data,text->len);
            } else if(owner&&!owner->is_proxy&&owner->is_regexp&&owner->class_ptr) {
                const tsc_regexp_t* regexp=owner->class_ptr;
                tsc_str_t* source=tsc_regexp_source(regexp);
                tsc_jsonbuf_byte(&output,'/');
                if(source)tsc_jsonbuf_append(&output,source->data,source->len);
                tsc_jsonbuf_byte(&output,'/');
                if(regexp->original_flags)tsc_jsonbuf_append(&output,regexp->original_flags->data,regexp->original_flags->len);
                frame->error=true;
            }
            frame->keys=tsc_reflect_own_keys(frame->value);frame->opened=true;
            if(!frame->error&&!frame->array&&owner&&!owner->is_proxy) {
                tsc_value_t prototype=tsc_object_get_prototype_of(owner);
                if(value_is_box(prototype)&&value_tag(prototype)==TSC_VALUE_TAG_NULL)console_inspect_append(&output,"[Object: null prototype] ");
            }
            if(!frame->error)tsc_jsonbuf_byte(&output,frame->array?'[':'{');
        }
        if(frame->next>=frame->keys->len) {
            if(frame->written)tsc_jsonbuf_byte(&output,' ');
            if(!frame->error||frame->written)tsc_jsonbuf_byte(&output,frame->array?']':'}');
            frame=frame->parent;continue;
        }
        tsc_value_t key=TSC_ARR(tsc_value_t,frame->keys,frame->next++);
        tsc_value_t descriptor=tsc_value_get_own_property_computed_descriptor(frame->value,key);
        frame->descriptor_root=tsc_value_gc_root(descriptor);
        if(!tsc_value_is_object(descriptor))continue;
        bool enumerable=tsc_value_is_truthy(tsc_value_get_prop(descriptor,tsc_str_from_lit("enumerable",10)));
        if(!hidden&&!enumerable)continue;
        if(frame->written++)console_inspect_append(&output,", ");
        else {
            if(frame->error)console_inspect_append(&output," {");
            tsc_jsonbuf_byte(&output,' ');
        }
        tsc_str_t* name=tsc_value_to_explicit_string(key);
        bool indexed=frame->array&&name&&name->len;
        for(size_t index=0;indexed&&index<name->len;++index)indexed=name->data[index]>='0'&&name->data[index]<='9';
        if(!indexed) {
            if(!enumerable)tsc_jsonbuf_byte(&output,'[');
            if(name)tsc_jsonbuf_append(&output,name->data,name->len);
            if(!enumerable)tsc_jsonbuf_byte(&output,']');
            console_inspect_append(&output,": ");
        }
        if(tsc_value_has_own_prop(descriptor,tsc_str_from_lit("get",3))) {
            bool getter=!tsc_value_is_undefined(tsc_value_get_prop(descriptor,tsc_str_from_lit("get",3)));
            bool setter=!tsc_value_is_undefined(tsc_value_get_prop(descriptor,tsc_str_from_lit("set",3)));
            console_inspect_append(&output,getter?(setter?"[Getter/Setter]":"[Getter]"):"[Setter]");continue;
        }
        console_inspect_frame_t* child=TSC_GC_MALLOC(sizeof(*child));memset(child,0,sizeof(*child));
        child->value=tsc_value_get_prop(descriptor,tsc_str_from_lit("value",5));child->root=tsc_value_gc_root(child->value);
        child->parent=frame;child->depth=frame->depth-1;frame=child;
    }
    return tsc_str_from_lit(output.data,output.len);
}
static tsc_str_t* console_argument_text(tsc_value_t value,char specifier) {
    bool numeric=specifier=='d'||specifier=='i'||specifier=='f';
    if(value_is_box(value)&&value_tag(value)==TSC_VALUE_TAG_SYMBOL)
        return numeric?tsc_str_from_lit("NaN",3):tsc_value_to_explicit_string(value);
    if(value_is_box(value)&&value_tag(value)==TSC_VALUE_TAG_BIGINT) {
        tsc_str_t* text=tsc_value_to_explicit_string(value);
        return specifier=='f'?console_number(tsc_parse_float(text)):tsc_str_concat(text,tsc_str_from_lit("n",1));
    }
    if(numeric) {
        if(specifier=='d')return console_number(tsc_value_to_number(value));
        tsc_str_t* text=tsc_value_to_string_coercion(value);
        return console_number(specifier=='i'?tsc_parse_int(text,10):tsc_parse_float(text));
    }
    if(specifier=='o'||specifier=='O'||tsc_value_is_array(value)||tsc_value_is_object(value)||
       (value_is_box(value)&&value_tag(value)==TSC_VALUE_TAG_FUNCTION))
        return console_inspect(value,specifier=='o',specifier=='s'?0:specifier=='o'?4:2);
    if(!value_is_box(value))return console_number(tsc_value_to_number(value));
    return tsc_value_to_explicit_string(value);
}
static tsc_str_t* console_render_strings(tsc_array_t* arguments,tsc_array_t* values,bool format) {
    tsc_jsonbuf_t output;tsc_jsonbuf_init(&output);
    size_t count=values?values->len:arguments?arguments->len:0,next=0;
    if(count) {
        tsc_str_t* first=values?console_argument_text(TSC_ARR(tsc_value_t,values,0),0):TSC_ARR(tsc_str_t*,arguments,0);next=1;
        for(size_t index=0;first&&index<first->len;++index) {
            char ch=first->data[index];
            if(!format||ch!='%'||index+1>=first->len){tsc_jsonbuf_byte(&output,ch);continue;}
            char spec=first->data[++index];
            if(spec=='%'){tsc_jsonbuf_byte(&output,'%');continue;}
            bool placeholder=spec=='s'||spec=='d'||spec=='i'||spec=='f'||spec=='o'||spec=='O'||spec=='c';
            if(placeholder&&next<count) {
                if(spec!='c') {
                    tsc_str_t* value=values?console_argument_text(TSC_ARR(tsc_value_t,values,next),spec):TSC_ARR(tsc_str_t*,arguments,next);
                    if(value)tsc_jsonbuf_append(&output,value->data,value->len);
                }
                ++next;
            } else {tsc_jsonbuf_byte(&output,'%');tsc_jsonbuf_byte(&output,spec);}
        }
    }
    for(size_t index=next;index<count;++index) {
        tsc_str_t* value=values?console_argument_text(TSC_ARR(tsc_value_t,values,index),0):TSC_ARR(tsc_str_t*,arguments,index);
        tsc_jsonbuf_byte(&output,' ');if(value)tsc_jsonbuf_append(&output,value->data,value->len);
    }
    return tsc_str_from_lit(output.data,output.len);
}
void console_write(FILE* stream,size_t count,va_list arguments) {
    tsc_array_t* strings=tsc_array_new(sizeof(tsc_str_t*),count);
    for(size_t index=0;index<count;++index){tsc_str_t* value=va_arg(arguments,tsc_str_t*);tsc_array_push_raw(strings,&value);}
    console_write_str(stream,console_render_strings(strings,NULL,count>1));fputc('\n',stream);
}
void tsc_console_write_values(bool error,tsc_array_t* arguments) {
    bool format=arguments&&arguments->len>1&&value_is_box(TSC_ARR(tsc_value_t,arguments,0))&&value_tag(TSC_ARR(tsc_value_t,arguments,0))==TSC_VALUE_TAG_STRING;
    tsc_str_t* text=tsc_str_to_well_formed(console_render_strings(NULL,arguments,format));
    if(!error&&tsc_test262_capture_console(text))return;
    FILE* stream=error?stderr:stdout;console_write_str(stream,text);fputc('\n',stream);
}

void tsc_console_log_n(size_t n, ...) {
    va_list ap; va_start(ap, n);
    console_write(stdout, n, ap);
    va_end(ap);
}

void tsc_console_error_n(size_t n, ...) {
    va_list ap; va_start(ap, n);
    console_write(stderr, n, ap);
    va_end(ap);
}

tsc_str_t* tsc_util_format_values(tsc_array_t* arguments) {
    tsc_array_t* volatile actuals = arguments;
    size_t n = actuals ? actuals->len : 0;
    if (n == 0) return tsc_str_from_lit("", 0);
    tsc_value_t* args = (tsc_value_t*)actuals->data;

    tsc_jsonbuf_t b;
    tsc_jsonbuf_init(&b);

    bool is_fmt_str = value_is_box(args[0]) && value_tag(args[0]) == TSC_VALUE_TAG_STRING;
    size_t next = 1;
    if (is_fmt_str) {
        const tsc_str_t* fmt = (const tsc_str_t*)value_ptr(args[0]);
        for (size_t i = 0; i < fmt->len; i++) {
            char ch = fmt->data[i];
            if (ch != '%' || i + 1 >= fmt->len) {
                tsc_jsonbuf_byte(&b, ch);
                continue;
            }
            char spec = fmt->data[++i];
            if (spec == '%') {
                tsc_jsonbuf_byte(&b, '%');
            } else if (spec == 's') {
                if (next < n) {
                    tsc_str_t* s = tsc_value_to_string(args[next++]);
                    tsc_jsonbuf_append(&b, s->data, s->len);
                } else {
                    tsc_jsonbuf_append(&b, "%s", 2);
                }
            } else if (spec == 'd' || spec == 'i') {
                if (next < n) {
                    double num = tsc_value_as_num(args[next++]);
                    if (isnan(num)) {
                        tsc_jsonbuf_append(&b, "NaN", 3);
                    } else {
                        tsc_jsonbuf_int(&b, (int64_t)num);
                    }
                } else {
                    tsc_jsonbuf_byte(&b, '%');
                    tsc_jsonbuf_byte(&b, spec);
                }
            } else if (spec == 'f') {
                if (next < n) {
                    double num = tsc_value_as_num(args[next++]);
                    if (isnan(num)) {
                        tsc_jsonbuf_append(&b, "NaN", 3);
                    } else {
                        tsc_str_t* s = tsc_str_from_num(num);
                        tsc_jsonbuf_append(&b, s->data, s->len);
                    }
                } else {
                    tsc_jsonbuf_append(&b, "%f", 2);
                }
            } else if (spec == 'j') {
                if (next < n) {
                    tsc_value_t val = args[next++];
                    if (value_is_box(val) && value_tag(val) == TSC_VALUE_TAG_UNDEFINED) {
                        tsc_jsonbuf_append(&b, "undefined", 9);
                    } else {
                        tsc_str_t* s = tsc_value_json_stringify(val);
                        tsc_jsonbuf_append(&b, s->data, s->len);
                    }
                } else {
                    tsc_jsonbuf_append(&b, "%j", 2);
                }
            } else {
                tsc_jsonbuf_byte(&b, '%');
                tsc_jsonbuf_byte(&b, spec);
            }
        }
    } else {
        next = 0;
    }

    for (size_t i = next; i < n; i++) {
        if (is_fmt_str || i > 0) {
            tsc_jsonbuf_byte(&b, ' ');
        }
        tsc_str_t* s = tsc_value_to_string(args[i]);
        tsc_jsonbuf_append(&b, s->data, s->len);
    }

    return tsc_jsonbuf_finish(&b);
}

bool tsc_instanceof(const char* type_chain, const char* class_name) {
    if (!type_chain || !class_name) return false;
    size_t n = strlen(class_name);
    for (const char* p = type_chain; (p = strstr(p, class_name)) != NULL; p += n) {
        if ((p == type_chain || p[-1] == '|') && p[n] == '|') return true;
    }
    return false;
}

/* ---------------- fs (sync) ---------------- */

/* Canonical host C-string boundary. C consumers stop at the first NUL, so a
 * string containing one would silently name a different path, program,
 * argument, host or variable. Every conversion therefore rejects embedded
 * NUL with Node's ERR_INVALID_ARG_VALUE TypeError instead of truncating. */
bool tsc_os_text_valid(const tsc_str_t* s) {
    return !s || !s->len || !memchr(s->data, '\0', s->len);
}

tsc_value_t tsc_os_nul_error(const tsc_str_t* s, const char* subject, tsc_os_text_kind_t kind) {
    return tsc_os_nul_error_subject(s, tsc_str_from_cstr(subject), kind);
}

tsc_value_t tsc_os_nul_error_subject(const tsc_str_t* s, tsc_str_t* subject, tsc_os_text_kind_t kind) {
    tsc_jsonbuf_t received; tsc_jsonbuf_init(&received);
    console_inspect_quote(&received, (tsc_str_t*)s);
    tsc_str_t* inspected = tsc_jsonbuf_finish(&received);
    if (tsc_str_utf16_length(inspected) > 128)
        inspected = tsc_str_concat(tsc_str_slice(inspected, 0, 128), tsc_str_from_lit("...", 3));
    const char* requirement = kind == TSC_OS_TEXT_PATH ? " must be a string, Uint8Array, or URL without null bytes. Received "
        : kind == TSC_OS_TEXT_FLAGS ? " is invalid. Received " : " must be a string without null bytes. Received ";
    tsc_str_t* message = tsc_str_concat(tsc_str_concat(tsc_str_concat(tsc_str_from_lit("The ", 4),
        subject), tsc_str_from_cstr(requirement)), inspected);
    tsc_error_t* error = tsc_error_new_named(tsc_str_from_lit("TypeError", 9), message);
    tsc_error_set_value_field(error, TSC_ERROR_VALUE_FIELD_code, tsc_value_string(tsc_str_from_lit("ERR_INVALID_ARG_VALUE", 21)));
    return tsc_value_error(error);
}

void tsc_os_text_check(const tsc_str_t* s, const char* subject, tsc_os_text_kind_t kind) {
    if (!tsc_os_text_valid(s)) tsc_throw_value(tsc_os_nul_error(s, subject, kind));
}

char* tsc_os_cstr(const tsc_str_t* s, const char* subject, tsc_os_text_kind_t kind) {
    tsc_os_text_check(s, subject, kind);
    return cstr_dup(s);
}

char* cstr_dup(const tsc_str_t* s) {
    /* Backstop for conversions not validated at their API boundary. */
    tsc_os_text_check(s, "argument", TSC_OS_TEXT_STRING);
    size_t len = s ? s->len : 0;
    if (len == SIZE_MAX) tsc_alloc_failure(len);
    char* c = (char*)malloc(len + 1);
    if (!c) tsc_alloc_failure(len + 1);
    if (len) memcpy(c, s->data, len);
    c[len] = '\0';
    return c;
}

#ifdef TSC_HAS_LIBUV
int fs_cp_recursive_cstr(const char* src, const char* dest, bool recursive, bool force, bool error_on_exist, bool dereference, bool verbatim_symlinks, int copy_flags, bool preserve_timestamps);
char* fs_join_path_cstr(const char* base, const char* name);

/* The build image provides libuv's SONAME but not its development headers.
 * These declarations cover only the stable fs request calls used here. The
 * opaque request storage is deliberately oversized and correctly aligned so
 * libuv can use its public uv_fs_t layout without a distro-specific header. */
typedef struct {
    max_align_t alignment;
    unsigned char opaque[1024];
} tsc_uv_fs_t;
typedef struct uv_loop_s uv_loop_t;
typedef struct {
    char* base;
    size_t len;
} tsc_uv_buf_t;
typedef struct {
    const char* name;
    int type;
} tsc_uv_dirent_t;
#define TSC_UV_DIRENT_FILE 1
#define TSC_UV_DIRENT_DIR 2
#define TSC_UV_DIRENT_LINK 3
#define TSC_UV_DIRENT_FIFO 4
#define TSC_UV_DIRENT_SOCKET 5
#define TSC_UV_DIRENT_CHAR 6
#define TSC_UV_DIRENT_BLOCK 7
typedef struct {
    tsc_uv_dirent_t* dirents;
    size_t nentries;
} tsc_uv_dir_t;
typedef struct {
    long tv_sec;
    long tv_nsec;
} tsc_uv_timespec_t;
typedef struct {
    uint64_t st_dev;
    uint64_t st_mode;
    uint64_t st_nlink;
    uint64_t st_uid;
    uint64_t st_gid;
    uint64_t st_rdev;
    uint64_t st_ino;
    uint64_t st_size;
    uint64_t st_blksize;
    uint64_t st_blocks;
    uint64_t st_flags;
    uint64_t st_gen;
    tsc_uv_timespec_t st_atim;
    tsc_uv_timespec_t st_mtim;
    tsc_uv_timespec_t st_ctim;
    tsc_uv_timespec_t st_birthtim;
} tsc_uv_stat_t;
typedef struct {
    uint64_t f_type;
    uint64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    uint64_t f_spare[4];
} tsc_uv_statfs_t;
typedef void (*tsc_uv_fs_cb)(tsc_uv_fs_t* req);

extern uv_loop_t* uv_default_loop(void);
extern int uv_run(uv_loop_t* loop, int mode);
extern int uv_fs_open(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, int flags, int mode, tsc_uv_fs_cb cb);
extern int uv_fs_read(uv_loop_t* loop, tsc_uv_fs_t* req, int file, const tsc_uv_buf_t bufs[], unsigned int nbufs, int64_t offset, tsc_uv_fs_cb cb);
extern int uv_fs_write(uv_loop_t* loop, tsc_uv_fs_t* req, int file, const tsc_uv_buf_t bufs[], unsigned int nbufs, int64_t offset, tsc_uv_fs_cb cb);
extern int uv_fs_opendir(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, tsc_uv_fs_cb cb);
extern int uv_fs_readdir(uv_loop_t* loop, tsc_uv_fs_t* req, tsc_uv_dir_t* dir, tsc_uv_fs_cb cb);
extern int uv_fs_closedir(uv_loop_t* loop, tsc_uv_fs_t* req, tsc_uv_dir_t* dir, tsc_uv_fs_cb cb);
extern int uv_fs_scandir(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, int flags, tsc_uv_fs_cb cb);
extern int uv_fs_scandir_next(const tsc_uv_fs_t* req, tsc_uv_dirent_t* ent);
extern int uv_fs_access(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, int mode, tsc_uv_fs_cb cb);
extern int uv_fs_stat(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, tsc_uv_fs_cb cb);
extern int uv_fs_lstat(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, tsc_uv_fs_cb cb);
extern int uv_fs_fstat(uv_loop_t* loop, tsc_uv_fs_t* req, int file, tsc_uv_fs_cb cb);
extern int uv_fs_fchmod(uv_loop_t* loop, tsc_uv_fs_t* req, int file, int mode, tsc_uv_fs_cb cb);
extern int uv_fs_fchown(uv_loop_t* loop, tsc_uv_fs_t* req, int file, int uid, int gid, tsc_uv_fs_cb cb);
extern int uv_fs_futime(uv_loop_t* loop, tsc_uv_fs_t* req, int file, double atime, double mtime, tsc_uv_fs_cb cb);
extern tsc_uv_stat_t* uv_fs_get_statbuf(tsc_uv_fs_t* req);
extern int uv_fs_statfs(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, tsc_uv_fs_cb cb);
extern void* uv_fs_get_ptr(const tsc_uv_fs_t* req);
extern const char* uv_fs_get_path(const tsc_uv_fs_t* req);
extern int uv_fs_copyfile(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, const char* new_path, int flags, tsc_uv_fs_cb cb);
extern int uv_fs_rename(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, const char* new_path, tsc_uv_fs_cb cb);
extern int uv_fs_symlink(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, const char* new_path, int flags, tsc_uv_fs_cb cb);
extern int uv_fs_link(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, const char* new_path, tsc_uv_fs_cb cb);
extern int uv_fs_utime(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, double atime, double mtime, tsc_uv_fs_cb cb);
extern int uv_fs_lutime(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, double atime, double mtime, tsc_uv_fs_cb cb);
extern int uv_fs_chmod(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, int mode, tsc_uv_fs_cb cb);
extern int uv_fs_chown(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, int uid, int gid, tsc_uv_fs_cb cb);
extern int uv_fs_lchown(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, int uid, int gid, tsc_uv_fs_cb cb);
extern int uv_fs_mkdir(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, int mode, tsc_uv_fs_cb cb);
extern int uv_fs_unlink(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, tsc_uv_fs_cb cb);
extern int uv_fs_rmdir(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, tsc_uv_fs_cb cb);
extern int uv_fs_ftruncate(uv_loop_t* loop, tsc_uv_fs_t* req, int file, int64_t offset, tsc_uv_fs_cb cb);
extern int uv_fs_fsync(uv_loop_t* loop, tsc_uv_fs_t* req, int file, tsc_uv_fs_cb cb);
extern int uv_fs_fdatasync(uv_loop_t* loop, tsc_uv_fs_t* req, int file, tsc_uv_fs_cb cb);
extern int uv_fs_readlink(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, tsc_uv_fs_cb cb);
extern int uv_fs_realpath(uv_loop_t* loop, tsc_uv_fs_t* req, const char* path, tsc_uv_fs_cb cb);
extern int uv_fs_mkdtemp(uv_loop_t* loop, tsc_uv_fs_t* req, const char* tpl, tsc_uv_fs_cb cb);
extern int uv_fs_close(uv_loop_t* loop, tsc_uv_fs_t* req, int file, tsc_uv_fs_cb cb);
extern int uv_cancel(void* req);
extern void uv_fs_req_cleanup(tsc_uv_fs_t* req);
extern ssize_t uv_fs_get_result(const tsc_uv_fs_t* req);

#define TSC_UV_RUN_ONCE 1
#define TSC_UV_RUN_NOWAIT 2
#define TSC_UV_READ_CHUNK ((size_t)65536)
#define TSC_UV_FS_COPYFILE_EXCL 0x0001

typedef struct tsc_fs_read_file_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    int fd;
    bool position_is_set;
    int64_t position;
    size_t max_len;
    size_t read_chunk_size;
    uint8_t* bytes;
    size_t len;
    size_t cap;
    tsc_uv_buf_t read_buf;
    bool want_buffer;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    tsc_str_t* result_encoding;
    tsc_str_t* error;
    struct tsc_fs_read_file_async* next;
    void* owner_object;
} tsc_fs_read_file_async_t;

static tsc_fs_read_file_async_t* g_tsc_fs_read_file_async = NULL;
static uv_loop_t* g_tsc_fs_uv_loop = NULL;
static void tsc_fs_stats_fill_uv(tsc_fs_stats_t* out, const tsc_uv_stat_t* st);
static tsc_fs_stats_t* tsc_fs_stats_new(void);

typedef struct tsc_fs_file_handle {
    int fd;
    bool closed;
} tsc_fs_file_handle_t;

typedef struct tsc_fs_open_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    int fd;
    bool req_pending;
    tsc_str_t* error;
    struct tsc_fs_open_async* next;
} tsc_fs_open_async_t;

typedef struct tsc_fs_file_handle_close_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    int fd;
    bool req_pending;
    struct tsc_fs_file_handle_close_async* next;
} tsc_fs_file_handle_close_async_t;

typedef struct tsc_fs_file_handle_io_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    tsc_value_t buffer_value;
    tsc_value_t result_value;
    tsc_buffer_t* buffer;
    tsc_uv_buf_t io_buf;
    int fd;
    size_t offset;
    size_t length;
    int64_t position;
    bool position_is_null;
    bool is_read;
    bool req_pending;
    tsc_str_t* error;
    struct tsc_fs_file_handle_io_async* next;
} tsc_fs_file_handle_io_async_t;

typedef struct tsc_fs_file_handle_vector_io_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    tsc_value_t buffers_value;
    tsc_array_t* buffers;
    tsc_uv_buf_t* io_bufs;
    unsigned int count;
    int fd;
    int64_t position;
    bool position_is_null;
    bool is_read;
    bool req_pending;
    tsc_str_t* error;
    struct tsc_fs_file_handle_vector_io_async* next;
} tsc_fs_file_handle_vector_io_async_t;

typedef struct tsc_fs_file_handle_stat_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    int fd;
    bool req_pending;
    const char* error_message;
    struct tsc_fs_file_handle_stat_async* next;
} tsc_fs_file_handle_stat_async_t;

typedef struct tsc_fs_file_handle_truncate_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    int fd;
    int64_t length;
    const char* error_message;
    struct tsc_fs_file_handle_truncate_async* next;
} tsc_fs_file_handle_truncate_async_t;

typedef struct tsc_fs_file_handle_sync_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    int fd;
    bool data_sync;
    const char* error_message;
    struct tsc_fs_file_handle_sync_async* next;
} tsc_fs_file_handle_sync_async_t;

typedef struct tsc_fs_file_handle_metadata_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    int fd;
    int operation;
    int mode;
    int uid;
    int gid;
    double atime;
    double mtime;
    const char* error_message;
    struct tsc_fs_file_handle_metadata_async* next;
} tsc_fs_file_handle_metadata_async_t;

typedef struct tsc_fs_file_handle_append_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    tsc_value_t data_value;
    tsc_value_t signal;
    tsc_buffer_t* buffer;
    int fd;
    size_t offset;
    bool flush;
    bool is_append;
    bool aborted;
    bool req_pending;
    tsc_str_t* error;
    tsc_uv_buf_t write_buf;
    struct tsc_fs_file_handle_append_async* next;
} tsc_fs_file_handle_append_async_t;

typedef struct tsc_fs_file_handle_read_lines {
    tsc_value_t iterator;
    tsc_child_event_target_t event;
    tsc_fs_file_handle_t* handle;
    tsc_promise_t* source;
    tsc_array_t* pending;
    tsc_str_t* content;
    size_t offset;
    tsc_value_t failure;
    bool auto_close;
    bool emit_close;
    bool close_started;
    bool close_emitted;
    bool loaded;
    bool closed;
    bool done;
    bool failed;
    bool failure_delivered;
} tsc_fs_file_handle_read_lines_t;

static tsc_fs_open_async_t* g_tsc_fs_open_async = NULL;
static tsc_fs_file_handle_close_async_t* g_tsc_fs_file_handle_close_async = NULL;
static tsc_fs_file_handle_io_async_t* g_tsc_fs_file_handle_io_async = NULL;
static tsc_fs_file_handle_vector_io_async_t* g_tsc_fs_file_handle_vector_io_async = NULL;
static tsc_fs_file_handle_stat_async_t* g_tsc_fs_file_handle_stat_async = NULL;
static tsc_fs_file_handle_truncate_async_t* g_tsc_fs_file_handle_truncate_async = NULL;
static tsc_fs_file_handle_sync_async_t* g_tsc_fs_file_handle_sync_async = NULL;
static tsc_fs_file_handle_metadata_async_t* g_tsc_fs_file_handle_metadata_async = NULL;
static tsc_fs_file_handle_append_async_t* g_tsc_fs_file_handle_append_async = NULL;

static bool tsc_fs_open_flags_from_string(const tsc_str_t* flags_str, int* out_flags) {
    char* flags_c = flags_str ? tsc_os_cstr(flags_str, "argument 'flags'", TSC_OS_TEXT_FLAGS) : NULL;
    const char* f = flags_c ? flags_c : "r";
    bool valid = true;
    int flags = 0;
    if (strcmp(f, "r") == 0) flags = O_RDONLY;
    else if (strcmp(f, "r+") == 0) flags = O_RDWR;
    else if (strcmp(f, "rs") == 0) flags = O_RDONLY | O_SYNC;
    else if (strcmp(f, "rs+") == 0) flags = O_RDWR | O_SYNC;
    else if (strcmp(f, "w") == 0) flags = O_WRONLY | O_CREAT | O_TRUNC;
    else if (strcmp(f, "wx") == 0 || strcmp(f, "xw") == 0) flags = O_WRONLY | O_CREAT | O_TRUNC | O_EXCL;
    else if (strcmp(f, "w+") == 0) flags = O_RDWR | O_CREAT | O_TRUNC;
    else if (strcmp(f, "wx+") == 0 || strcmp(f, "xw+") == 0) flags = O_RDWR | O_CREAT | O_TRUNC | O_EXCL;
    else if (strcmp(f, "a") == 0) flags = O_WRONLY | O_CREAT | O_APPEND;
    else if (strcmp(f, "ax") == 0 || strcmp(f, "xa") == 0) flags = O_WRONLY | O_CREAT | O_APPEND | O_EXCL;
    else if (strcmp(f, "a+") == 0) flags = O_RDWR | O_CREAT | O_APPEND;
    else if (strcmp(f, "ax+") == 0 || strcmp(f, "xa+") == 0) flags = O_RDWR | O_CREAT | O_APPEND | O_EXCL;
    else if (strcmp(f, "as") == 0) flags = O_WRONLY | O_CREAT | O_APPEND | O_SYNC;
    else if (strcmp(f, "as+") == 0) flags = O_RDWR | O_CREAT | O_APPEND | O_SYNC;
    else valid = false;
    free(flags_c);
    if (valid && out_flags) *out_flags = flags;
    return valid;
}

int tsc_fs_open_flags_value(tsc_value_t value) {
    if(!value_is_box(value)) {
        double number=tsc_value_as_num(value);
        if(!isfinite(number)||floor(number)!=number||number<0||number>INT_MAX)tsc_throw_error(TSC_ERROR_RANGE,tsc_str_from_cstr("filesystem flags must be an unsigned integer"));
        return (int)number;
    }
    int flags;
    if(value_tag(value)!=TSC_VALUE_TAG_STRING||!tsc_fs_open_flags_from_string(value_ptr(value),&flags))tsc_throw_error(TSC_ERROR_TYPE,tsc_str_from_cstr("filesystem flag cannot be represented"));
    return flags;
}
static void tsc_fs_open_async_remove(tsc_fs_open_async_t* task) {
    tsc_fs_open_async_t** cursor = &g_tsc_fs_open_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_file_handle_close_async_remove(tsc_fs_file_handle_close_async_t* task) {
    tsc_fs_file_handle_close_async_t** cursor = &g_tsc_fs_file_handle_close_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_file_handle_close_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_file_handle_close_async_t* task = (tsc_fs_file_handle_close_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(tsc_str_from_cstr("fs.promises.open: could not close file handle")));
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    tsc_fs_file_handle_close_async_remove(task);
}

static void tsc_fs_file_handle_io_async_remove(tsc_fs_file_handle_io_async_t* task) {
    tsc_fs_file_handle_io_async_t** cursor = &g_tsc_fs_file_handle_io_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static tsc_value_t tsc_fs_file_handle_io_result(const tsc_fs_file_handle_io_async_t* task, ssize_t result) {
    tsc_object_t* object = tsc_object_new();
    tsc_object_set(
        object,
        tsc_str_from_lit(task->is_read ? "bytesRead" : "bytesWritten", task->is_read ? 9 : 12),
        tsc_value_num((double)result)
    );
    tsc_object_set(object, tsc_str_from_lit("buffer", 6), task->result_value);
    return tsc_value_object(object);
}

static void tsc_fs_file_handle_io_async_finish(tsc_fs_file_handle_io_async_t* task, bool success, ssize_t result) {
    if (success) {
        tsc_promise_fulfill_in_place(task->promise, tsc_fs_file_handle_io_result(task, result));
    } else {
        tsc_promise_reject_in_place(
            task->promise,
            tsc_value_string(task->error ? task->error : tsc_str_from_cstr("fs.promises.FileHandle: I/O failed"))
        );
    }
    tsc_fs_file_handle_io_async_remove(task);
}

static void tsc_fs_file_handle_io_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_file_handle_io_async_t* task = (tsc_fs_file_handle_io_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr(task->is_read
            ? "fs.promises.FileHandle.read: I/O failed"
            : "fs.promises.FileHandle.write: I/O failed");
        tsc_fs_file_handle_io_async_finish(task, false, result);
        return;
    }
    tsc_fs_file_handle_io_async_finish(task, true, result);
}

static void tsc_fs_file_handle_vector_io_async_remove(tsc_fs_file_handle_vector_io_async_t* task) {
    tsc_fs_file_handle_vector_io_async_t** cursor = &g_tsc_fs_file_handle_vector_io_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static tsc_value_t tsc_fs_file_handle_vector_io_result(const tsc_fs_file_handle_vector_io_async_t* task, ssize_t result) {
    tsc_object_t* object = tsc_object_new();
    tsc_object_set(
        object,
        tsc_str_from_lit(task->is_read ? "bytesRead" : "bytesWritten", task->is_read ? 9 : 12),
        tsc_value_num((double)result)
    );
    tsc_object_set(object, tsc_str_from_lit("buffers", 7), task->buffers_value);
    return tsc_value_object(object);
}

static void tsc_fs_file_handle_vector_io_async_finish(tsc_fs_file_handle_vector_io_async_t* task, bool success, ssize_t result) {
    if (success) {
        tsc_promise_fulfill_in_place(task->promise, tsc_fs_file_handle_vector_io_result(task, result));
    } else {
        tsc_promise_reject_in_place(
            task->promise,
            tsc_value_string(task->error ? task->error : tsc_str_from_cstr("fs.promises.FileHandle: vector I/O failed"))
        );
    }
    tsc_fs_file_handle_vector_io_async_remove(task);
}

static void tsc_fs_file_handle_vector_io_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_file_handle_vector_io_async_t* task = (tsc_fs_file_handle_vector_io_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr(task->is_read
            ? "fs.promises.FileHandle.readv: I/O failed"
            : "fs.promises.FileHandle.writev: I/O failed");
        tsc_fs_file_handle_vector_io_async_finish(task, false, result);
        return;
    }
    tsc_fs_file_handle_vector_io_async_finish(task, true, result);
}

static void tsc_fs_file_handle_stat_async_remove(tsc_fs_file_handle_stat_async_t* task) {
    tsc_fs_file_handle_stat_async_t** cursor = &g_tsc_fs_file_handle_stat_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_file_handle_stat_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_file_handle_stat_async_t* task = (tsc_fs_file_handle_stat_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_promise_reject_in_place(
            task->promise,
            tsc_value_string(tsc_str_from_cstr(task->error_message))
        );
        tsc_fs_file_handle_stat_async_remove(task);
        return;
    }
    tsc_uv_stat_t* statbuf = uv_fs_get_statbuf(req);
    if (!statbuf) {
        uv_fs_req_cleanup(req);
        tsc_promise_reject_in_place(
            task->promise,
            tsc_value_string(tsc_str_from_cstr(task->error_message))
        );
        tsc_fs_file_handle_stat_async_remove(task);
        return;
    }
    tsc_fs_stats_t* stats = tsc_fs_stats_new();
    tsc_fs_stats_fill_uv(stats, statbuf);
    uv_fs_req_cleanup(req);
    tsc_promise_fulfill_in_place(task->promise, stats?tsc_value_fs_stats(stats):tsc_value_undefined());
    tsc_fs_file_handle_stat_async_remove(task);
}

static tsc_promise_t* tsc_fs_fstat_async_start(int fd, const char* error_message) {
    if (fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(error_message)));
    }
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_file_handle_stat_async_t* task = (tsc_fs_file_handle_stat_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_stat_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->fd = fd;
    task->error_message = error_message;
    task->next = g_tsc_fs_file_handle_stat_async;
    g_tsc_fs_file_handle_stat_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_fstat(g_tsc_fs_uv_loop, &task->req, task->fd, tsc_fs_file_handle_stat_async_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_promise_reject_in_place(
            promise,
            tsc_value_string(tsc_str_from_cstr(error_message))
        );
        tsc_fs_file_handle_stat_async_remove(task);
    } else {
        task->req_pending = true;
    }
    return promise;
}

static tsc_promise_t* tsc_fs_file_handle_stat_start(tsc_fs_file_handle_t* handle) {
    if (!handle || handle->closed || handle->fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle is closed")));
    }
    return tsc_fs_fstat_async_start(handle->fd, "fs.promises.FileHandle.stat: could not stat file handle");
}

tsc_promise_t* tsc_fs_promises_fstat_async(double fd) {
    return tsc_fs_fstat_async_start((int)fd, "fs.promises.fstat: could not stat file descriptor");
}

static tsc_value_t tsc_fs_file_handle_stat_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    return tsc_value_promise(tsc_fs_file_handle_stat_start((tsc_fs_file_handle_t*)env));
}

static void tsc_fs_file_handle_truncate_async_remove(tsc_fs_file_handle_truncate_async_t* task) {
    tsc_fs_file_handle_truncate_async_t** cursor = &g_tsc_fs_file_handle_truncate_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_file_handle_truncate_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_file_handle_truncate_async_t* task = (tsc_fs_file_handle_truncate_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_promise_reject_in_place(
            task->promise,
            tsc_value_string(tsc_str_from_cstr(task->error_message))
        );
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    tsc_fs_file_handle_truncate_async_remove(task);
}

static tsc_promise_t* tsc_fs_file_handle_truncate_request_start(
    int fd,
    int64_t length,
    const char* error_message
) {
    const char* resolved_error = error_message
        ? error_message
        : "fs.promises.FileHandle.truncate: could not truncate file handle";
    if (fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(resolved_error)));
    }
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_file_handle_truncate_async_t* task = (tsc_fs_file_handle_truncate_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_truncate_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->fd = fd;
    task->length = length;
    task->error_message = resolved_error;
    task->next = g_tsc_fs_file_handle_truncate_async;
    g_tsc_fs_file_handle_truncate_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_ftruncate(g_tsc_fs_uv_loop, &task->req, task->fd, task->length, tsc_fs_file_handle_truncate_async_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_promise_reject_in_place(
            promise,
            tsc_value_string(tsc_str_from_cstr(task->error_message))
        );
        tsc_fs_file_handle_truncate_async_remove(task);
    }
    return promise;
}

static tsc_promise_t* tsc_fs_file_handle_truncate_start(tsc_fs_file_handle_t* handle, tsc_array_t* args) {
    if (!handle || handle->closed || handle->fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle is closed")));
    }
    int64_t length = 0;
    if (args && args->len > 0 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0))) {
        tsc_value_t length_value = TSC_ARR(tsc_value_t, args, 0);
        if (!tsc_value_number_is_safe_integer(length_value)) {
            tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle.truncate length must be a safe integer"));
            return NULL;
        }
        double length_number = tsc_value_as_num(length_value);
        if (length_number < 0.0) {
            tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle.truncate length must be non-negative"));
            return NULL;
        }
        length = (int64_t)length_number;
    }
    return tsc_fs_file_handle_truncate_request_start(handle->fd, length, NULL);
}

static tsc_value_t tsc_fs_file_handle_truncate_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    return tsc_value_promise(tsc_fs_file_handle_truncate_start((tsc_fs_file_handle_t*)env, args));
}

tsc_promise_t* tsc_fs_promises_ftruncate_async(double fd, double length) {
    const char* error_message = "fs.promises.ftruncate: could not truncate file descriptor";
    if (!isfinite(fd) || fd < 0.0 || fd != floor(fd) || fd > (double)INT_MAX ||
        !isfinite(length) || length < 0.0 || length != floor(length) || length > 9007199254740991.0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(error_message)));
    }
    return tsc_fs_file_handle_truncate_request_start((int)fd, (int64_t)length, error_message);
}

static void tsc_fs_file_handle_sync_async_remove(tsc_fs_file_handle_sync_async_t* task) {
    tsc_fs_file_handle_sync_async_t** cursor = &g_tsc_fs_file_handle_sync_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_file_handle_sync_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_file_handle_sync_async_t* task = (tsc_fs_file_handle_sync_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_promise_reject_in_place(
            task->promise,
            tsc_value_string(tsc_str_from_cstr(task->error_message))
        );
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    tsc_fs_file_handle_sync_async_remove(task);
}

static tsc_promise_t* tsc_fs_file_handle_sync_request_start(
    int fd,
    bool data_sync,
    const char* error_message
) {
    const char* resolved_error = error_message
        ? error_message
        : (data_sync
            ? "fs.promises.FileHandle.datasync: could not sync file handle"
            : "fs.promises.FileHandle.sync: could not sync file handle");
    if (fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(resolved_error)));
    }
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_file_handle_sync_async_t* task = (tsc_fs_file_handle_sync_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_sync_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->fd = fd;
    task->data_sync = data_sync;
    task->error_message = resolved_error;
    task->next = g_tsc_fs_file_handle_sync_async;
    g_tsc_fs_file_handle_sync_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = data_sync
        ? uv_fs_fdatasync(g_tsc_fs_uv_loop, &task->req, task->fd, tsc_fs_file_handle_sync_async_cb)
        : uv_fs_fsync(g_tsc_fs_uv_loop, &task->req, task->fd, tsc_fs_file_handle_sync_async_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_promise_reject_in_place(
            promise,
            tsc_value_string(tsc_str_from_cstr(task->error_message))
        );
        tsc_fs_file_handle_sync_async_remove(task);
    }
    return promise;
}

static tsc_promise_t* tsc_fs_file_handle_sync_start(tsc_fs_file_handle_t* handle, bool data_sync) {
    if (!handle || handle->closed || handle->fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle is closed")));
    }
    return tsc_fs_file_handle_sync_request_start(handle->fd, data_sync, NULL);
}

static tsc_value_t tsc_fs_file_handle_sync_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    return tsc_value_promise(tsc_fs_file_handle_sync_start((tsc_fs_file_handle_t*)env, false));
}

static tsc_value_t tsc_fs_file_handle_datasync_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    return tsc_value_promise(tsc_fs_file_handle_sync_start((tsc_fs_file_handle_t*)env, true));
}

tsc_promise_t* tsc_fs_promises_fsync_async(double fd) {
    const char* error_message = "fs.promises.fsync: could not sync file descriptor";
    if (!isfinite(fd) || fd < 0.0 || fd != floor(fd) || fd > (double)INT_MAX) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(error_message)));
    }
    return tsc_fs_file_handle_sync_request_start((int)fd, false, error_message);
}

tsc_promise_t* tsc_fs_promises_fdatasync_async(double fd) {
    const char* error_message = "fs.promises.fdatasync: could not sync file descriptor";
    if (!isfinite(fd) || fd < 0.0 || fd != floor(fd) || fd > (double)INT_MAX) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(error_message)));
    }
    return tsc_fs_file_handle_sync_request_start((int)fd, true, error_message);
}

static void tsc_fs_file_handle_append_async_remove(tsc_fs_file_handle_append_async_t* task) {
    tsc_fs_file_handle_append_async_t** cursor = &g_tsc_fs_file_handle_append_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static const char* tsc_fs_file_handle_append_error(const tsc_fs_file_handle_append_async_t* task, bool flush) {
    if (flush) return task->is_append
        ? "fs.promises.FileHandle.appendFile: could not flush file"
        : "fs.promises.FileHandle.writeFile: could not flush file";
    return task->is_append
        ? "fs.promises.FileHandle.appendFile: could not append file"
        : "fs.promises.FileHandle.writeFile: could not write file";
}

static void tsc_fs_file_handle_append_async_finish(tsc_fs_file_handle_append_async_t* task, bool success) {
    if (!task->aborted) {
        if (success) {
            tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
        } else {
            tsc_promise_reject_in_place(
                task->promise,
                tsc_value_string(task->error ? task->error : tsc_str_from_cstr(tsc_fs_file_handle_append_error(task, false)))
            );
        }
    }
    tsc_fs_file_handle_append_async_remove(task);
}

static void tsc_fs_file_handle_append_async_abort(void* env) {
    tsc_fs_file_handle_append_async_t* task = (tsc_fs_file_handle_append_async_t*)env;
    if (!task || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    }
}

static void tsc_fs_file_handle_append_async_fsync_cb(tsc_uv_fs_t* req);

static void tsc_fs_file_handle_append_async_write_next(tsc_fs_file_handle_append_async_t* task);

static void tsc_fs_file_handle_append_async_flush_or_finish(tsc_fs_file_handle_append_async_t* task, bool success) {
    if (success && task->flush && !task->aborted) {
        task->flush = false;
        int rc = uv_fs_fsync(g_tsc_fs_uv_loop, &task->req, task->fd, tsc_fs_file_handle_append_async_fsync_cb);
        if (rc < 0) {
            task->req_pending = false;
            uv_fs_req_cleanup(&task->req);
            task->error = tsc_str_from_cstr(tsc_fs_file_handle_append_error(task, true));
            tsc_fs_file_handle_append_async_finish(task, false);
        } else {
            task->req_pending = true;
        }
        return;
    }
    tsc_fs_file_handle_append_async_finish(task, success);
}

static void tsc_fs_file_handle_append_async_fsync_cb(tsc_uv_fs_t* req) {
    tsc_fs_file_handle_append_async_t* task = (tsc_fs_file_handle_append_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr(tsc_fs_file_handle_append_error(task, true));
        tsc_fs_file_handle_append_async_finish(task, false);
        return;
    }
    tsc_fs_file_handle_append_async_finish(task, true);
}

static void tsc_fs_file_handle_append_async_write_cb(tsc_uv_fs_t* req) {
    tsc_fs_file_handle_append_async_t* task = (tsc_fs_file_handle_append_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (task->aborted) {
        tsc_fs_file_handle_append_async_finish(task, false);
        return;
    }
    if (result < 0 || result == 0) {
        task->error = tsc_str_from_cstr(tsc_fs_file_handle_append_error(task, false));
        tsc_fs_file_handle_append_async_flush_or_finish(task, false);
        return;
    }
    task->offset += (size_t)result;
    tsc_fs_file_handle_append_async_write_next(task);
}

static void tsc_fs_file_handle_append_async_write_next(tsc_fs_file_handle_append_async_t* task) {
    if (task->aborted) {
        tsc_fs_file_handle_append_async_finish(task, false);
        return;
    }
    if (task->offset == task->buffer->len) {
        tsc_fs_file_handle_append_async_flush_or_finish(task, true);
        return;
    }
    task->write_buf.base = (char*)task->buffer->data + task->offset;
    task->write_buf.len = task->buffer->len - task->offset;
    int rc = uv_fs_write(
        g_tsc_fs_uv_loop,
        &task->req,
        task->fd,
        &task->write_buf,
        1,
        -1,
        tsc_fs_file_handle_append_async_write_cb
    );
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr(tsc_fs_file_handle_append_error(task, false));
        tsc_fs_file_handle_append_async_flush_or_finish(task, false);
    } else {
        task->req_pending = true;
    }
}

static tsc_str_t* tsc_fs_file_handle_append_encoding(tsc_value_t options, bool is_append) {
    if (tsc_value_is_nullish(options)) return NULL;
    tsc_value_t encoding_value = options;
    if (value_is_box(options) && value_tag(options) == TSC_VALUE_TAG_OBJECT) {
        encoding_value = tsc_value_get_prop(options, tsc_str_from_lit("encoding", 8));
    }
    if (tsc_value_is_nullish(encoding_value)) return NULL;
    if (!value_is_box(encoding_value) || value_tag(encoding_value) != TSC_VALUE_TAG_STRING) {
        tsc_throw_str(tsc_str_from_cstr(is_append
            ? "fs.promises.FileHandle.appendFile encoding must be UTF-8, ASCII, Latin-1, binary, hex, or base64"
            : "fs.promises.FileHandle.writeFile encoding must be UTF-8, ASCII, Latin-1, binary, hex, or base64"));
        return NULL;
    }
    tsc_str_t* encoding = tsc_value_as_string(encoding_value);
    if (!str_lit_eq(encoding, "utf8") && !str_lit_eq(encoding, "utf-8") &&
        !str_lit_eq(encoding, "hex") && !str_lit_eq(encoding, "base64") &&
        !buffer_encoding_is_latin1(encoding) && !buffer_encoding_is_ascii(encoding)) {
        tsc_throw_str(tsc_str_from_cstr(is_append
            ? "fs.promises.FileHandle.appendFile encoding must be UTF-8, ASCII, Latin-1, binary, hex, or base64"
            : "fs.promises.FileHandle.writeFile encoding must be UTF-8, ASCII, Latin-1, binary, hex, or base64"));
        return NULL;
    }
    return encoding;
}

static bool tsc_fs_file_handle_append_flush(tsc_value_t options) {
    if (!value_is_box(options) || value_tag(options) != TSC_VALUE_TAG_OBJECT) return false;
    tsc_value_t flush = tsc_value_get_prop(options, tsc_str_from_lit("flush", 5));
    return !tsc_value_is_undefined(flush) && tsc_value_as_bool(flush);
}

static tsc_value_t tsc_fs_file_handle_append_signal(tsc_value_t options) {
    if (!value_is_box(options) || value_tag(options) != TSC_VALUE_TAG_OBJECT) {
        return tsc_value_undefined();
    }
    return tsc_value_get_prop(options, tsc_str_from_lit("signal", 6));
}

static tsc_promise_t* tsc_fs_file_handle_append_start(tsc_fs_file_handle_t* handle, tsc_array_t* args, bool is_append) {
    if (!args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr(is_append
            ? "fs.promises.FileHandle.appendFile needs string or Buffer data"
            : "fs.promises.FileHandle.writeFile needs string or Buffer data"));
        return NULL;
    }
    if (!handle || handle->closed || handle->fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle is closed")));
    }
    tsc_value_t data_value = TSC_ARR(tsc_value_t, args, 0);
    tsc_value_t options = args->len > 1 ? TSC_ARR(tsc_value_t, args, 1) : tsc_value_undefined();
    tsc_str_t* encoding = args->len > 1 ? tsc_fs_file_handle_append_encoding(options, is_append) : NULL;
    tsc_value_t signal = tsc_fs_file_handle_append_signal(options);
    tsc_buffer_t* buffer = NULL;
    if (value_is_box(data_value) && value_tag(data_value) == TSC_VALUE_TAG_STRING) {
        buffer = tsc_buffer_from_str(tsc_value_as_string(data_value), encoding);
    } else if (tsc_util_types_is_typed_array(data_value)) {
        buffer = tsc_value_as_buffer(data_value);
    } else {
        tsc_throw_str(tsc_str_from_cstr(is_append
            ? "fs.promises.FileHandle.appendFile needs string or Buffer data"
            : "fs.promises.FileHandle.writeFile needs string or Buffer data"));
        return NULL;
    }

    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_file_handle_append_async_t* task = (tsc_fs_file_handle_append_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_append_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->data_value = data_value;
    task->signal = signal;
    task->buffer = buffer;
    task->fd = handle->fd;
    task->flush = args->len > 1 && tsc_fs_file_handle_append_flush(options);
    task->is_append = is_append;
    task->next = g_tsc_fs_file_handle_append_async;
    g_tsc_fs_file_handle_append_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    if (tsc_abort_signal_is_aborted(signal)) {
        tsc_fs_file_handle_append_async_abort(task);
        tsc_fs_file_handle_append_async_remove(task);
        return promise;
    }
    tsc_fs_file_handle_append_async_write_next(task);
    if (task->req_pending) {
        tsc_abort_signal_add_callback(signal, tsc_fs_file_handle_append_async_abort, task);
    }
    return promise;
}

static tsc_value_t tsc_fs_file_handle_append_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    return tsc_value_promise(tsc_fs_file_handle_append_start((tsc_fs_file_handle_t*)env, args, true));
}

static tsc_value_t tsc_fs_file_handle_write_file_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    return tsc_value_promise(tsc_fs_file_handle_append_start((tsc_fs_file_handle_t*)env, args, false));
}

static tsc_value_t tsc_fs_file_handle_read_file_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args);
static tsc_value_t tsc_fs_file_handle_read_lines_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args);

enum {
    TSC_FS_FILE_HANDLE_CHMOD = 1,
    TSC_FS_FILE_HANDLE_CHOWN = 2,
    TSC_FS_FILE_HANDLE_UTIMES = 3,
};

static void tsc_fs_file_handle_metadata_async_remove(tsc_fs_file_handle_metadata_async_t* task) {
    tsc_fs_file_handle_metadata_async_t** cursor = &g_tsc_fs_file_handle_metadata_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static const char* tsc_fs_file_handle_metadata_error(int operation) {
    switch (operation) {
        case TSC_FS_FILE_HANDLE_CHMOD: return "fs.promises.FileHandle.chmod: could not change mode";
        case TSC_FS_FILE_HANDLE_CHOWN: return "fs.promises.FileHandle.chown: could not change ownership";
        default: return "fs.promises.FileHandle.utimes: could not update timestamps";
    }
}

static const char* tsc_fs_file_handle_metadata_resolved_error(int operation, const char* error_message) {
    return error_message ? error_message : tsc_fs_file_handle_metadata_error(operation);
}

static void tsc_fs_file_handle_metadata_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_file_handle_metadata_async_t* task = (tsc_fs_file_handle_metadata_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_promise_reject_in_place(
            task->promise,
            tsc_value_string(tsc_str_from_cstr(task->error_message))
        );
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    tsc_fs_file_handle_metadata_async_remove(task);
}

static double tsc_fs_file_handle_metadata_integer(tsc_value_t value, const char* message) {
    if (!tsc_value_number_is_safe_integer(value)) {
        tsc_throw_str(tsc_str_from_cstr(message));
        return 0.0;
    }
    double number = tsc_value_as_num(value);
    if (number < 0.0) {
        tsc_throw_str(tsc_str_from_cstr(message));
        return 0.0;
    }
    if (number > (double)INT_MAX) {
        tsc_throw_str(tsc_str_from_cstr(message));
        return 0.0;
    }
    return number;
}

static double tsc_fs_file_handle_metadata_time(tsc_value_t value) {
    if (tsc_util_types_is_date(value)) {
        double number = tsc_date_get_time(tsc_value_as_date(value)) / 1000.0;
        if (isnan(number) || isinf(number)) {
            tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle.utimes times must be finite numbers or Date values"));
            return 0.0;
        }
        return number;
    }
    double number = tsc_value_as_num(value);
    if (isnan(number) || isinf(number)) {
        tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle.utimes times must be finite numbers or Date values"));
        return 0.0;
    }
    return number;
}

static tsc_promise_t* tsc_fs_file_handle_metadata_request_start(
    int fd,
    int operation,
    int mode,
    int uid,
    int gid,
    double atime,
    double mtime,
    const char* error_message
) {
    const char* resolved_error = tsc_fs_file_handle_metadata_resolved_error(operation, error_message);
    if (fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(resolved_error)));
    }
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_file_handle_metadata_async_t* task = (tsc_fs_file_handle_metadata_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_metadata_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->fd = fd;
    task->operation = operation;
    task->mode = mode;
    task->uid = uid;
    task->gid = gid;
    task->atime = atime;
    task->mtime = mtime;
    task->error_message = resolved_error;
    task->next = g_tsc_fs_file_handle_metadata_async;
    g_tsc_fs_file_handle_metadata_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc;
    switch (operation) {
        case TSC_FS_FILE_HANDLE_CHMOD:
            rc = uv_fs_fchmod(g_tsc_fs_uv_loop, &task->req, task->fd, task->mode, tsc_fs_file_handle_metadata_async_cb);
            break;
        case TSC_FS_FILE_HANDLE_CHOWN:
            rc = uv_fs_fchown(g_tsc_fs_uv_loop, &task->req, task->fd, task->uid, task->gid, tsc_fs_file_handle_metadata_async_cb);
            break;
        default:
            rc = uv_fs_futime(g_tsc_fs_uv_loop, &task->req, task->fd, task->atime, task->mtime, tsc_fs_file_handle_metadata_async_cb);
            break;
    }
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_promise_reject_in_place(
            task->promise,
            tsc_value_string(tsc_str_from_cstr(task->error_message))
        );
        tsc_fs_file_handle_metadata_async_remove(task);
    }
    return promise;
}

static tsc_promise_t* tsc_fs_file_handle_metadata_start(tsc_fs_file_handle_t* handle, tsc_array_t* args, int operation) {
    if (!handle || handle->closed || handle->fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle is closed")));
    }
    size_t required = operation == TSC_FS_FILE_HANDLE_CHMOD ? 1 : 2;
    if (!args || args->len < required) {
        tsc_throw_str(tsc_str_from_cstr(operation == TSC_FS_FILE_HANDLE_CHMOD
            ? "fs.promises.FileHandle.chmod needs a mode"
            : operation == TSC_FS_FILE_HANDLE_CHOWN
                ? "fs.promises.FileHandle.chown needs uid and gid"
                : "fs.promises.FileHandle.utimes needs atime and mtime"));
        return NULL;
    }

    int mode = 0;
    int uid = 0;
    int gid = 0;
    double atime = 0.0;
    double mtime = 0.0;
    if (operation == TSC_FS_FILE_HANDLE_CHMOD) {
        mode = (int)tsc_fs_file_handle_metadata_integer(
            TSC_ARR(tsc_value_t, args, 0),
            "fs.promises.FileHandle.chmod mode must be a non-negative safe integer"
        );
    } else if (operation == TSC_FS_FILE_HANDLE_CHOWN) {
        uid = (int)tsc_fs_file_handle_metadata_integer(
            TSC_ARR(tsc_value_t, args, 0),
            "fs.promises.FileHandle.chown uid must be a non-negative safe integer"
        );
        gid = (int)tsc_fs_file_handle_metadata_integer(
            TSC_ARR(tsc_value_t, args, 1),
            "fs.promises.FileHandle.chown gid must be a non-negative safe integer"
        );
    } else {
        atime = tsc_fs_file_handle_metadata_time(TSC_ARR(tsc_value_t, args, 0));
        mtime = tsc_fs_file_handle_metadata_time(TSC_ARR(tsc_value_t, args, 1));
    }
    return tsc_fs_file_handle_metadata_request_start(handle->fd, operation, mode, uid, gid, atime, mtime, NULL);
}

static tsc_value_t tsc_fs_file_handle_chmod_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    return tsc_value_promise(tsc_fs_file_handle_metadata_start((tsc_fs_file_handle_t*)env, args, TSC_FS_FILE_HANDLE_CHMOD));
}

static tsc_value_t tsc_fs_file_handle_chown_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    return tsc_value_promise(tsc_fs_file_handle_metadata_start((tsc_fs_file_handle_t*)env, args, TSC_FS_FILE_HANDLE_CHOWN));
}

static tsc_value_t tsc_fs_file_handle_utimes_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    return tsc_value_promise(tsc_fs_file_handle_metadata_start((tsc_fs_file_handle_t*)env, args, TSC_FS_FILE_HANDLE_UTIMES));
}

tsc_promise_t* tsc_fs_promises_fchmod_async(double fd, double mode) {
    const char* error_message = "fs.promises.fchmod: could not change mode";
    if (!isfinite(fd) || fd < 0.0 || fd != floor(fd) || fd > (double)INT_MAX) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(error_message)));
    }
    return tsc_fs_file_handle_metadata_request_start((int)fd, TSC_FS_FILE_HANDLE_CHMOD, (int)mode, 0, 0, 0.0, 0.0, error_message);
}

tsc_promise_t* tsc_fs_promises_fchown_async(double fd, double uid, double gid) {
    const char* error_message = "fs.promises.fchown: could not change ownership";
    if (!isfinite(fd) || fd < 0.0 || fd != floor(fd) || fd > (double)INT_MAX) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(error_message)));
    }
    return tsc_fs_file_handle_metadata_request_start((int)fd, TSC_FS_FILE_HANDLE_CHOWN, 0, (int)uid, (int)gid, 0.0, 0.0, error_message);
}

tsc_promise_t* tsc_fs_promises_futimes_async(double fd, double atime, double mtime) {
    const char* error_message = "fs.promises.futimes: could not update timestamps";
    if (!isfinite(fd) || fd < 0.0 || fd != floor(fd) || fd > (double)INT_MAX ||
        !isfinite(atime) || !isfinite(mtime)) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(error_message)));
    }
    return tsc_fs_file_handle_metadata_request_start((int)fd, TSC_FS_FILE_HANDLE_UTIMES, 0, 0, 0, atime, mtime, error_message);
}

static size_t tsc_fs_file_handle_io_index(tsc_value_t value) {
    if (!tsc_value_number_is_safe_integer(value)) {
        tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle I/O offsets and lengths must be safe integers"));
        return 0;
    }
    double number = tsc_value_as_num(value);
    if (number < 0.0) {
        tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle I/O offsets and lengths must be non-negative"));
        return 0;
    }
    return (size_t)number;
}

static tsc_value_t tsc_fs_file_handle_io_option(tsc_value_t options, const char* name, size_t length) {
    return tsc_value_get_prop(options, tsc_str_from_lit(name, length));
}

static tsc_promise_t* tsc_fs_file_handle_io_start(tsc_fs_file_handle_t* handle, tsc_array_t* args, bool is_read, tsc_value_t result_value) {
    if (!args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle I/O needs a Buffer"));
        return NULL;
    }
    tsc_value_t buffer_value = TSC_ARR(tsc_value_t, args, 0);
    tsc_buffer_t* buffer = tsc_value_as_buffer(buffer_value);
    if (!handle || handle->closed || handle->fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle is closed")));
    }

    size_t offset = 0;
    size_t length = buffer->len;
    bool position_is_null = true;
    int64_t position = 0;
    bool options_form = args->len > 1 && tsc_value_is_object(TSC_ARR(tsc_value_t, args, 1));
    if (options_form) {
        tsc_value_t options = TSC_ARR(tsc_value_t, args, 1);
        tsc_value_t offset_value = tsc_fs_file_handle_io_option(options, "offset", 6);
        tsc_value_t length_value = tsc_fs_file_handle_io_option(options, "length", 6);
        tsc_value_t position_value = tsc_fs_file_handle_io_option(options, "position", 8);
        if (!tsc_value_is_undefined(offset_value)) {
            offset = tsc_fs_file_handle_io_index(offset_value);
        }
        if (!tsc_value_is_undefined(length_value)) {
            length = tsc_fs_file_handle_io_index(length_value);
        } else if (offset <= buffer->len) {
            length = buffer->len - offset;
        }
        if (!tsc_value_is_undefined(position_value) && !tsc_value_is_nullish(position_value)) {
            if (!tsc_value_number_is_safe_integer(position_value)) {
                tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle position must be a safe integer or null"));
                return NULL;
            }
            double position_number = tsc_value_as_num(position_value);
            if (position_number < 0.0) {
                tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle position must be non-negative"));
                return NULL;
            }
            position = (int64_t)position_number;
            position_is_null = false;
        }
    } else {
        if (args->len > 1 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 1))) {
            offset = tsc_fs_file_handle_io_index(TSC_ARR(tsc_value_t, args, 1));
        }
        if (args->len > 2 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 2))) {
            length = tsc_fs_file_handle_io_index(TSC_ARR(tsc_value_t, args, 2));
        }
        if (args->len > 3 && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 3))) {
            tsc_value_t position_value = TSC_ARR(tsc_value_t, args, 3);
            if (!tsc_value_number_is_safe_integer(position_value)) {
                tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle position must be a safe integer or null"));
                return NULL;
            }
            double position_number = tsc_value_as_num(position_value);
            if (position_number < 0.0) {
                tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle position must be non-negative"));
                return NULL;
            }
            position = (int64_t)position_number;
            position_is_null = false;
        }
    }
    if (offset > buffer->len || length > buffer->len - offset) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle I/O range is out of bounds")));
    }
    if (length == 0) {
        tsc_fs_file_handle_io_async_t empty;
        memset(&empty, 0, sizeof(empty));
        empty.buffer_value = buffer_value;
        empty.is_read = is_read;
        return tsc_promise_resolve(tsc_fs_file_handle_io_result(&empty, 0));
    }

    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_file_handle_io_async_t* task = (tsc_fs_file_handle_io_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_io_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->buffer_value = buffer_value;
    task->result_value = tsc_value_is_undefined(result_value) ? buffer_value : result_value;
    task->buffer = buffer;
    task->fd = handle->fd;
    task->offset = offset;
    task->length = length;
    task->position = position;
    task->position_is_null = position_is_null;
    task->is_read = is_read;
    task->io_buf.base = (char*)buffer->data + offset;
    task->io_buf.len = length;
    task->next = g_tsc_fs_file_handle_io_async;
    g_tsc_fs_file_handle_io_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int64_t request_position = position_is_null ? -1 : position;
    int rc = is_read
        ? uv_fs_read(g_tsc_fs_uv_loop, &task->req, task->fd, &task->io_buf, 1, request_position, tsc_fs_file_handle_io_async_cb)
        : uv_fs_write(g_tsc_fs_uv_loop, &task->req, task->fd, &task->io_buf, 1, request_position, tsc_fs_file_handle_io_async_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr(is_read
            ? "fs.promises.FileHandle.read: I/O failed"
            : "fs.promises.FileHandle.write: I/O failed");
        tsc_fs_file_handle_io_async_finish(task, false, -1);
    } else {
        task->req_pending = true;
    }
    return promise;
}

static tsc_buffer_t* tsc_fs_file_handle_vector_buffer(tsc_array_t* buffers, size_t index) {
    return tsc_value_as_buffer(TSC_ARR(tsc_value_t, buffers, index));
}

static tsc_promise_t* tsc_fs_file_handle_vector_io_start(tsc_fs_file_handle_t* handle, tsc_array_t* args, bool is_read) {
    if (!args || args->len < 1) {
        tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle vector I/O needs a Buffer[]"));
        return NULL;
    }
    tsc_value_t buffers_value = TSC_ARR(tsc_value_t, args, 0);
    if (!tsc_value_is_array(buffers_value)) {
        tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle vector I/O needs a Buffer[]"));
        return NULL;
    }
    tsc_array_t* buffers = tsc_value_as_array(buffers_value);
    if (!handle || handle->closed || handle->fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle is closed")));
    }
    if (buffers->len > (size_t)UINT_MAX) {
        tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle vector I/O has too many buffers"));
        return NULL;
    }

    bool position_is_null = true;
    int64_t position = 0;
    if (args->len > 1 && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 1))) {
        tsc_value_t position_value = TSC_ARR(tsc_value_t, args, 1);
        if (!tsc_value_number_is_safe_integer(position_value)) {
            tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle position must be a safe integer or null"));
            return NULL;
        }
        double position_number = tsc_value_as_num(position_value);
        if (position_number < 0.0) {
            tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle position must be non-negative"));
            return NULL;
        }
        position = (int64_t)position_number;
        position_is_null = false;
    }

    if (buffers->len == 0) {
        tsc_fs_file_handle_vector_io_async_t empty;
        memset(&empty, 0, sizeof(empty));
        empty.buffers_value = buffers_value;
        empty.is_read = is_read;
        return tsc_promise_resolve(tsc_fs_file_handle_vector_io_result(&empty, 0));
    }

    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_file_handle_vector_io_async_t* task = (tsc_fs_file_handle_vector_io_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_vector_io_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->buffers_value = buffers_value;
    task->buffers = buffers;
    task->io_bufs = (tsc_uv_buf_t*)TSC_GC_MALLOC(tsc_alloc_size((size_t)(buffers->len), sizeof(tsc_uv_buf_t)));
    task->count = (unsigned int)buffers->len;
    task->fd = handle->fd;
    task->position = position;
    task->position_is_null = position_is_null;
    task->is_read = is_read;
    for (size_t i = 0; i < buffers->len; i++) {
        tsc_buffer_t* buffer = tsc_fs_file_handle_vector_buffer(buffers, i);
        if (!buffer) {
            tsc_promise_reject_in_place(
                promise,
                tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle vector I/O needs a Buffer[]"))
            );
            return promise;
        }
        task->io_bufs[i].base = (char*)buffer->data;
        task->io_bufs[i].len = buffer->len;
    }
    task->next = g_tsc_fs_file_handle_vector_io_async;
    g_tsc_fs_file_handle_vector_io_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int64_t request_position = position_is_null ? -1 : position;
    int rc = is_read
        ? uv_fs_read(g_tsc_fs_uv_loop, &task->req, task->fd, task->io_bufs, task->count, request_position, tsc_fs_file_handle_vector_io_async_cb)
        : uv_fs_write(g_tsc_fs_uv_loop, &task->req, task->fd, task->io_bufs, task->count, request_position, tsc_fs_file_handle_vector_io_async_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr(is_read
            ? "fs.promises.FileHandle.readv: I/O failed"
            : "fs.promises.FileHandle.writev: I/O failed");
        tsc_fs_file_handle_vector_io_async_finish(task, false, -1);
    } else {
        task->req_pending = true;
    }
    return promise;
}

static tsc_value_t tsc_fs_file_handle_read_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    if (args && args->len > 0 && tsc_util_types_is_typed_array(TSC_ARR(tsc_value_t, args, 0))) {
        return tsc_value_promise(tsc_fs_file_handle_io_start((tsc_fs_file_handle_t*)env, args, true, tsc_value_undefined()));
    }
    if (args && args->len > 0 && !tsc_value_is_undefined(TSC_ARR(tsc_value_t, args, 0)) && !tsc_value_is_object(TSC_ARR(tsc_value_t, args, 0))) {
        return tsc_value_promise(tsc_fs_file_handle_io_start((tsc_fs_file_handle_t*)env, args, true, tsc_value_undefined()));
    }

    tsc_value_t options = args && args->len > 0 ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
    tsc_value_t buffer_value = tsc_value_is_undefined(options)
        ? tsc_value_undefined()
        : tsc_fs_file_handle_io_option(options, "buffer", 6);
    if (tsc_value_is_undefined(buffer_value)) {
        buffer_value = tsc_value_buffer(tsc_buffer_alloc(16384.0, 0.0));
    }
    tsc_array_t* io_args = tsc_array_new(sizeof(tsc_value_t), tsc_value_is_undefined(options) ? 1 : 2);
    tsc_array_push_raw(io_args, &buffer_value);
    if (!tsc_value_is_undefined(options)) {
        tsc_array_push_raw(io_args, &options);
    }
    return tsc_value_promise(tsc_fs_file_handle_io_start((tsc_fs_file_handle_t*)env, io_args, true, tsc_value_undefined()));
}

static tsc_value_t tsc_fs_file_handle_write_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    if (args && args->len > 0) {
        tsc_value_t data = TSC_ARR(tsc_value_t, args, 0);
        if (value_is_box(data) && value_tag(data) == TSC_VALUE_TAG_STRING) {
            tsc_str_t* encoding = NULL;
            tsc_value_t position = tsc_value_null();
            if (args->len > 1 && tsc_value_is_object(TSC_ARR(tsc_value_t, args, 1))) {
                tsc_value_t options = TSC_ARR(tsc_value_t, args, 1);
                tsc_value_t position_value = tsc_value_get_prop(options, tsc_str_from_lit("position", 8));
                if (!tsc_value_is_undefined(position_value)) {
                    position = position_value;
                }
                tsc_value_t encoding_value = tsc_value_get_prop(options, tsc_str_from_lit("encoding", 8));
                if (!tsc_value_is_undefined(encoding_value) && !tsc_value_is_nullish(encoding_value)) {
                    if (!value_is_box(encoding_value) || value_tag(encoding_value) != TSC_VALUE_TAG_STRING) {
                        tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle.write encoding must be a string"));
                        return tsc_value_undefined();
                    }
                    encoding = tsc_value_as_string(encoding_value);
                }
            } else {
                position = args->len > 1 ? TSC_ARR(tsc_value_t, args, 1) : tsc_value_null();
            }
            if (args->len > 2 && !tsc_value_is_nullish(TSC_ARR(tsc_value_t, args, 2))) {
                tsc_value_t encoding_value = TSC_ARR(tsc_value_t, args, 2);
                if (!value_is_box(encoding_value) || value_tag(encoding_value) != TSC_VALUE_TAG_STRING) {
                    tsc_throw_str(tsc_str_from_cstr("fs.promises.FileHandle.write encoding must be a string"));
                    return tsc_value_undefined();
                }
                encoding = tsc_value_as_string(encoding_value);
            }
            tsc_buffer_t* buffer = tsc_buffer_from_str(tsc_value_as_string(data), encoding);
            tsc_value_t buffer_value = tsc_value_buffer(buffer);
            tsc_array_t* io_args = tsc_array_new(sizeof(tsc_value_t), 4);
            tsc_value_t offset = tsc_value_num(0.0);
            tsc_value_t length = tsc_value_num((double)buffer->len);
            tsc_array_push_raw(io_args, &buffer_value);
            tsc_array_push_raw(io_args, &offset);
            tsc_array_push_raw(io_args, &length);
            tsc_array_push_raw(io_args, &position);
            return tsc_value_promise(tsc_fs_file_handle_io_start((tsc_fs_file_handle_t*)env, io_args, false, data));
        }
    }
    return tsc_value_promise(tsc_fs_file_handle_io_start((tsc_fs_file_handle_t*)env, args, false, tsc_value_undefined()));
}

static tsc_value_t tsc_fs_file_handle_readv_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    return tsc_value_promise(tsc_fs_file_handle_vector_io_start((tsc_fs_file_handle_t*)env, args, true));
}

static tsc_value_t tsc_fs_file_handle_writev_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    return tsc_value_promise(tsc_fs_file_handle_vector_io_start((tsc_fs_file_handle_t*)env, args, false));
}

static tsc_promise_t* tsc_fs_file_handle_close_start(tsc_fs_file_handle_t* handle) {
    if (!handle || handle->closed) return tsc_promise_resolve(tsc_value_undefined());
    handle->closed = true;
    int fd = handle->fd;
    handle->fd = -1;
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_file_handle_close_async_t* task = (tsc_fs_file_handle_close_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_close_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->fd = fd;
    task->next = g_tsc_fs_file_handle_close_async;
    g_tsc_fs_file_handle_close_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_close(g_tsc_fs_uv_loop, &task->req, fd, tsc_fs_file_handle_close_async_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_promise_reject_in_place(promise, tsc_value_string(tsc_str_from_cstr("fs.promises.open: could not close file handle")));
        tsc_fs_file_handle_close_async_remove(task);
    } else {
        task->req_pending = true;
    }
    return promise;
}

static tsc_value_t tsc_fs_file_handle_close_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    return tsc_value_promise(tsc_fs_file_handle_close_start((tsc_fs_file_handle_t*)env));
}

static tsc_value_t tsc_fs_file_handle_value(int fd) {
    tsc_fs_file_handle_t* handle = (tsc_fs_file_handle_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_t));
    handle->fd = fd;
    handle->closed = false;
    tsc_object_t* object = tsc_object_new();
    tsc_object_define(object, tsc_str_from_lit("fd", 2), tsc_value_num((double)fd), false, true, false);
    tsc_object_set(object, tsc_str_from_lit("read", 4), tsc_value_function_builtin_named(
        tsc_fs_file_handle_read_builtin,
        handle,
        1.0,
        tsc_str_from_lit("read", 4)
    ));
    tsc_object_set(object, tsc_str_from_lit("write", 5), tsc_value_function_builtin_named(
        tsc_fs_file_handle_write_builtin,
        handle,
        1.0,
        tsc_str_from_lit("write", 5)
    ));
    tsc_object_set(object, tsc_str_from_lit("readv", 5), tsc_value_function_builtin_named(
        tsc_fs_file_handle_readv_builtin,
        handle,
        1.0,
        tsc_str_from_lit("readv", 5)
    ));
    tsc_object_set(object, tsc_str_from_lit("writev", 6), tsc_value_function_builtin_named(
        tsc_fs_file_handle_writev_builtin,
        handle,
        1.0,
        tsc_str_from_lit("writev", 6)
    ));
    tsc_object_set(object, tsc_str_from_lit("appendFile", 10), tsc_value_function_builtin_named(
        tsc_fs_file_handle_append_builtin,
        handle,
        1.0,
        tsc_str_from_lit("appendFile", 10)
    ));
    tsc_object_set(object, tsc_str_from_lit("writeFile", 9), tsc_value_function_builtin_named(
        tsc_fs_file_handle_write_file_builtin,
        handle,
        1.0,
        tsc_str_from_lit("writeFile", 9)
    ));
    tsc_object_set(object, tsc_str_from_lit("readFile", 8), tsc_value_function_builtin_named(
        tsc_fs_file_handle_read_file_builtin,
        handle,
        0.0,
        tsc_str_from_lit("readFile", 8)
    ));
    tsc_object_set(object, tsc_str_from_lit("readLines", 9), tsc_value_function_builtin_named(
        tsc_fs_file_handle_read_lines_builtin,
        handle,
        0.0,
        tsc_str_from_lit("readLines", 9)
    ));
    tsc_object_set(object, tsc_str_from_lit("chmod", 5), tsc_value_function_builtin_named(
        tsc_fs_file_handle_chmod_builtin,
        handle,
        1.0,
        tsc_str_from_lit("chmod", 5)
    ));
    tsc_object_set(object, tsc_str_from_lit("chown", 5), tsc_value_function_builtin_named(
        tsc_fs_file_handle_chown_builtin,
        handle,
        2.0,
        tsc_str_from_lit("chown", 5)
    ));
    tsc_object_set(object, tsc_str_from_lit("utimes", 6), tsc_value_function_builtin_named(
        tsc_fs_file_handle_utimes_builtin,
        handle,
        2.0,
        tsc_str_from_lit("utimes", 6)
    ));
    tsc_object_set(object, tsc_str_from_lit("stat", 4), tsc_value_function_builtin_named(
        tsc_fs_file_handle_stat_builtin,
        handle,
        0.0,
        tsc_str_from_lit("stat", 4)
    ));
    tsc_object_set(object, tsc_str_from_lit("truncate", 8), tsc_value_function_builtin_named(
        tsc_fs_file_handle_truncate_builtin,
        handle,
        1.0,
        tsc_str_from_lit("truncate", 8)
    ));
    tsc_object_set(object, tsc_str_from_lit("sync", 4), tsc_value_function_builtin_named(
        tsc_fs_file_handle_sync_builtin,
        handle,
        0.0,
        tsc_str_from_lit("sync", 4)
    ));
    tsc_object_set(object, tsc_str_from_lit("datasync", 8), tsc_value_function_builtin_named(
        tsc_fs_file_handle_datasync_builtin,
        handle,
        0.0,
        tsc_str_from_lit("datasync", 8)
    ));
    tsc_object_set(object, tsc_str_from_lit("close", 5), tsc_value_function_builtin_named(
        tsc_fs_file_handle_close_builtin,
        handle,
        0.0,
        tsc_str_from_lit("close", 5)
    ));
    tsc_object_set(object, tsc_symbol_property_key(tsc_symbol_async_dispose()), tsc_value_function_builtin_named(
        tsc_fs_file_handle_close_builtin,
        handle,
        0.0,
        tsc_str_from_lit("asyncDispose", 12)
    ));
    return tsc_value_object(object);
}

static void tsc_fs_open_async_finish(tsc_fs_open_async_t* task, bool success) {
    if (success) {
        tsc_promise_fulfill_in_place(task->promise, tsc_fs_file_handle_value(task->fd));
    } else {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(task->error ? task->error : tsc_str_from_cstr("fs.promises.open: could not open file")));
    }
    tsc_fs_open_async_remove(task);
    free(task->path);
}

static void tsc_fs_open_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_open_async_t* task = (tsc_fs_open_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.promises.open: could not open file");
        tsc_fs_open_async_finish(task, false);
        return;
    }
    task->fd = (int)result;
    tsc_fs_open_async_finish(task, true);
}

tsc_promise_t* tsc_fs_promises_open_async(const tsc_str_t* path, const tsc_str_t* flags_str, double flags_num, bool flags_is_num, double mode) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    if (!flags_is_num && !tsc_os_text_valid(flags_str)) return tsc_promise_reject(tsc_os_nul_error(flags_str, "argument 'flags'", TSC_OS_TEXT_FLAGS));
    tsc_promise_t* promise = tsc_promise_pending();
    int open_flags = 0;
    if (flags_is_num) {
        open_flags = (int)flags_num;
    } else if (!tsc_fs_open_flags_from_string(flags_str, &open_flags)) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.open: unsupported flags")));
    }
    tsc_fs_open_async_t* task = (tsc_fs_open_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_open_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->next = g_tsc_fs_open_async;
    g_tsc_fs_open_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_open(g_tsc_fs_uv_loop, &task->req, task->path, open_flags, mode >= 0.0 ? (int)mode : 0666, tsc_fs_open_async_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr("fs.promises.open: could not open file");
        tsc_fs_open_async_finish(task, false);
    } else {
        task->req_pending = true;
    }
    return promise;
}

static void tsc_fs_read_file_async_remove(tsc_fs_read_file_async_t* task) {
    tsc_fs_read_file_async_t** cursor = &g_tsc_fs_read_file_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_read_file_async_finish(tsc_fs_read_file_async_t* task, bool success) {
    if (!task->aborted) {
        if (success) {
            if (task->want_buffer) {
                tsc_buffer_t* out = tsc_buffer_alloc((double)task->len, 0.0);
                if (task->len > 0) memcpy(out->data, task->bytes, task->len);
                if (task->path) {
                    tsc_promise_fulfill_in_place(task->promise, tsc_value_buffer(out));
                } else {
                    tsc_promise_fulfill_in_place(task->promise, tsc_value_buffer(out));
                }
            } else {
                tsc_str_t* out = str_alloc(task->len);
                if (task->len > 0) memcpy((char*)out->data, task->bytes, task->len);
                ((char*)out->data)[task->len] = '\0';
                out->len = task->len;
                if (task->result_encoding) {
                    out = tsc_buffer_to_string(tsc_buffer_from_str(out, NULL), task->result_encoding);
                }
                tsc_promise_fulfill_in_place(task->promise, tsc_value_string(out));
            }
        } else {
            tsc_promise_reject_in_place(
                task->promise,
                tsc_value_string(task->error ? task->error : tsc_str_from_cstr(task->path
                    ? "fs.readFileSync: could not read file"
                    : "fs.promises.FileHandle.readFile: could not read file"))
            );
        }
    }
    free(task->path);
    tsc_fs_read_file_async_remove(task);
}

static void tsc_fs_read_file_async_abort(void* env) {
    tsc_fs_read_file_async_t* task = (tsc_fs_read_file_async_t*)env;
    if (!task || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    }
}

static void tsc_fs_read_file_async_close_cb(tsc_uv_fs_t* req);

static void tsc_fs_read_file_async_close_or_finish(tsc_fs_read_file_async_t* task, bool success) {
    if (!task->path) {
        tsc_fs_read_file_async_finish(task, success);
        return;
    }
    int rc = uv_fs_close(g_tsc_fs_uv_loop, &task->req, task->fd, tsc_fs_read_file_async_close_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        if (success) task->error = tsc_str_from_cstr("fs.readFileSync: could not close file");
        tsc_fs_read_file_async_finish(task, false);
    } else {
        task->req_pending = true;
    }
}

static void tsc_fs_read_file_async_close_cb(tsc_uv_fs_t* req) {
    tsc_fs_read_file_async_t* task = (tsc_fs_read_file_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.readFileSync: could not close file");
        tsc_fs_read_file_async_finish(task, false);
        return;
    }
    tsc_fs_read_file_async_finish(task, task->error == NULL);
}

static void tsc_fs_read_file_async_read_cb(tsc_uv_fs_t* req);

static void tsc_fs_read_file_async_read_next(tsc_fs_read_file_async_t* task) {
    size_t request_len = task->read_chunk_size;
    if (task->max_len > 0) {
        if (task->len >= task->max_len) {
            tsc_fs_read_file_async_close_or_finish(task, true);
            return;
        }
        if (request_len > task->max_len - task->len) request_len = task->max_len - task->len;
    }
    if (request_len == 0) {
        tsc_fs_read_file_async_close_or_finish(task, true);
        return;
    }
    if (task->cap - task->len < request_len) {
        size_t next_cap = task->cap == 0 ? TSC_UV_READ_CHUNK : task->cap * 2;
        if (next_cap < task->len + request_len) next_cap = task->len + request_len;
        task->bytes = (uint8_t*)TSC_GC_REALLOC(task->bytes, next_cap);
        task->cap = next_cap;
    }
    task->read_buf.base = (char*)task->bytes + task->len;
    task->read_buf.len = request_len;
    int rc = uv_fs_read(
        g_tsc_fs_uv_loop,
        &task->req,
        task->fd,
        &task->read_buf,
        1,
        task->path
            ? (int64_t)task->len
            : (task->position_is_set ? task->position + (int64_t)task->len : -1),
        tsc_fs_read_file_async_read_cb
    );
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr(task->path
            ? "fs.readFileSync: could not read file"
            : "fs.promises.FileHandle.readFile: could not read file");
        tsc_fs_read_file_async_close_or_finish(task, false);
    } else {
        task->req_pending = true;
    }
}

static void tsc_fs_read_file_async_read_cb(tsc_uv_fs_t* req) {
    tsc_fs_read_file_async_t* task = (tsc_fs_read_file_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (task->aborted) {
        if (task->fd >= 0) tsc_fs_read_file_async_close_or_finish(task, false);
        else tsc_fs_read_file_async_finish(task, false);
        return;
    }
    if (result < 0) {
        task->error = tsc_str_from_cstr(task->path
            ? "fs.readFileSync: could not read file"
            : "fs.promises.FileHandle.readFile: could not read file");
        tsc_fs_read_file_async_close_or_finish(task, false);
        return;
    }
    if (result == 0) {
        tsc_fs_read_file_async_close_or_finish(task, true);
        return;
    }
    task->len += (size_t)result;
    tsc_fs_read_file_async_read_next(task);
}

static void tsc_fs_read_file_async_open_cb(tsc_uv_fs_t* req) {
    tsc_fs_read_file_async_t* task = (tsc_fs_read_file_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.readFileSync: could not open file");
        tsc_fs_read_file_async_finish(task, false);
        return;
    }
    task->fd = (int)result;
    if (task->aborted) {
        tsc_fs_read_file_async_close_or_finish(task, false);
        return;
    }
    tsc_fs_read_file_async_read_next(task);
}

static tsc_promise_t* tsc_fs_promises_read_file_options_async(
    const tsc_str_t* path,
    bool want_buffer,
    tsc_str_t* result_encoding,
    tsc_value_t signal
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_read_file_async_t* task = (tsc_fs_read_file_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_read_file_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->fd = -1;
    task->want_buffer = want_buffer;
    task->read_chunk_size = TSC_UV_READ_CHUNK;
    task->signal = signal;
    task->result_encoding = result_encoding;
    task->next = g_tsc_fs_read_file_async;
    g_tsc_fs_read_file_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_open(g_tsc_fs_uv_loop, &task->req, task->path, O_RDONLY, 0, tsc_fs_read_file_async_open_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr("fs.readFileSync: could not open file");
        tsc_fs_read_file_async_finish(task, false);
    } else {
        task->req_pending = true;
        tsc_abort_signal_add_callback(signal, tsc_fs_read_file_async_abort, task);
    }
    return promise;
}

tsc_promise_t* tsc_fs_promises_read_file_async(const tsc_str_t* path, bool want_buffer, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_read_file_options_async(path, want_buffer, NULL, signal);
}

tsc_promise_t* tsc_fs_promises_read_file_encoded_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_read_file_options_async(path, false, encoding, signal);
}

static bool tsc_fs_file_handle_read_file_options(
    tsc_value_t options,
    bool* want_buffer,
    tsc_str_t** result_encoding,
    tsc_value_t* signal_out,
    bool allow_extended_encodings,
    bool read_lines
) {
    *want_buffer = true;
    *result_encoding = NULL;
    if (signal_out) *signal_out = tsc_value_undefined();
    if (tsc_value_is_nullish(options)) return true;

    tsc_value_t encoding_value = options;
    if (value_is_box(options) && value_tag(options) == TSC_VALUE_TAG_OBJECT) {
        tsc_value_t option_signal = tsc_value_get_prop(options, tsc_str_from_lit("signal", 6));
        if (signal_out && !tsc_value_is_nullish(option_signal)) *signal_out = option_signal;
        encoding_value = tsc_value_get_prop(options, tsc_str_from_lit("encoding", 8));
    }
    if (tsc_value_is_nullish(encoding_value)) return true;
    if (!value_is_box(encoding_value) || value_tag(encoding_value) != TSC_VALUE_TAG_STRING) {
        tsc_throw_str(tsc_str_from_cstr(
            read_lines
                ? "fs.promises.FileHandle.readLines encoding must be UTF-8, ASCII, Latin-1, binary, hex, base64, or null"
                : "fs.promises.FileHandle.readFile encoding must be UTF-8, ASCII, Latin-1, binary, hex, base64, buffer, or null"
        ));
        return false;
    }
    tsc_str_t* encoding = tsc_value_as_string(encoding_value);
    if (str_lit_eq(encoding, "buffer")) return true;
    bool supported = str_lit_eq(encoding, "utf8") || str_lit_eq(encoding, "utf-8") ||
        str_lit_eq(encoding, "hex") || str_lit_eq(encoding, "base64");
    if (allow_extended_encodings) {
        supported = supported || buffer_encoding_is_latin1(encoding) || buffer_encoding_is_ascii(encoding);
    }
    if (!supported) {
        tsc_throw_str(tsc_str_from_cstr(
            allow_extended_encodings
                ? (read_lines
                    ? "fs.promises.FileHandle.readLines encoding must be UTF-8, ASCII, Latin-1, binary, hex, base64, or null"
                    : "fs.promises.FileHandle.readFile encoding must be UTF-8, ASCII, Latin-1, binary, hex, base64, buffer, or null")
                : "fs.promises.FileHandle.readFile encoding must be UTF-8, hex, base64, buffer, or null"
        ));
        return false;
    }
    *want_buffer = false;
    *result_encoding = encoding;
    return true;
}

static tsc_promise_t* tsc_fs_file_handle_read_file_start(
    tsc_fs_file_handle_t* handle,
    tsc_value_t owner_value,
    tsc_array_t* args,
    tsc_value_t signal,
    bool position_is_set,
    int64_t position,
    size_t max_len,
    bool allow_extended_encodings,
    bool read_lines,
    size_t read_chunk_size
) {
    if (!handle || handle->closed || handle->fd < 0) {
        return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr("fs.promises.FileHandle is closed")));
    }

    bool want_buffer = true;
    tsc_str_t* result_encoding = NULL;
    tsc_value_t option_signal = tsc_value_undefined();
    tsc_value_t options = args && args->len > 0 ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
    if (!tsc_fs_file_handle_read_file_options(
        options,
        &want_buffer,
        &result_encoding,
        &option_signal,
        allow_extended_encodings,
        read_lines
    )) return NULL;
    if (!tsc_value_is_nullish(option_signal)) signal = option_signal;

    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_read_file_async_t* task = (tsc_fs_read_file_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_read_file_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->fd = handle->fd;
    task->position_is_set = position_is_set;
    task->position = position;
    task->max_len = max_len;
    task->read_chunk_size = read_chunk_size;
    task->owner_object = value_is_box(owner_value) && value_tag(owner_value) == TSC_VALUE_TAG_OBJECT
        ? value_ptr(owner_value)
        : NULL;
    task->want_buffer = want_buffer;
    task->signal = signal;
    task->result_encoding = result_encoding;
    task->next = g_tsc_fs_read_file_async;
    g_tsc_fs_read_file_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    if (tsc_abort_signal_is_aborted(signal)) {
        tsc_fs_read_file_async_abort(task);
        tsc_fs_read_file_async_remove(task);
        return promise;
    }
    tsc_fs_read_file_async_read_next(task);
    if (task->req_pending) {
        tsc_abort_signal_add_callback(signal, tsc_fs_read_file_async_abort, task);
    }
    return promise;
}

static tsc_value_t tsc_fs_file_handle_read_file_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    return tsc_value_promise(tsc_fs_file_handle_read_file_start(
        (tsc_fs_file_handle_t*)env,
        this_arg,
        args,
        tsc_value_undefined(),
        false,
        0,
        0,
        true,
        false,
        TSC_UV_READ_CHUNK
    ));
}


static void tsc_fs_file_handle_read_lines_remove_first(tsc_array_t* values) {
    if (!values || values->len == 0) return;
    if (values->len > 1) {
        memmove(values->data, (char*)values->data + values->es, (values->len - 1) * values->es);
    }
    values->len--;
}

static void tsc_fs_file_handle_read_lines_auto_close(tsc_fs_file_handle_read_lines_t* state) {
    if (!state || !state->auto_close || state->close_started) return;
    state->close_started = true;
    (void)tsc_fs_file_handle_close_start(state->handle);
}

static void tsc_fs_file_handle_read_lines_emit_close(tsc_fs_file_handle_read_lines_t* state) {
    if (!state || !state->emit_close || state->close_emitted || !state->event.emitter) return;
    state->close_emitted = true;
    tsc_array_t* empty = tsc_array_new(sizeof(tsc_value_t), 1);
    (void)tsc_event_emitter_emit(state->event.emitter, tsc_str_from_lit("close", 5), empty);
}

static bool tsc_fs_file_handle_read_lines_next_value(
    tsc_fs_file_handle_read_lines_t* state,
    tsc_str_t** out_line
) {
    if (!state || !state->content || state->offset >= state->content->len) return false;
    const char* data = state->content->data;
    size_t start = state->offset;
    size_t index = start;
    while (index < state->content->len && data[index] != '\n' && data[index] != '\r') index++;
    size_t end = index;
    if (index < state->content->len) {
        if (data[index] == '\r' && index + 1 < state->content->len && data[index + 1] == '\n') {
            state->offset = index + 2;
        } else {
            state->offset = index + 1;
        }
    } else {
        state->offset = state->content->len;
    }
    if (out_line) *out_line = tsc_str_from_lit(data + start, end - start);
    return true;
}

static void tsc_fs_file_handle_read_lines_drain(tsc_fs_file_handle_read_lines_t* state) {
    if (!state || !state->pending) return;
    if (state->failed) {
        if (state->pending->len > 0) {
            tsc_promise_t* promise = TSC_ARR(tsc_promise_t*, state->pending, 0);
            tsc_fs_file_handle_read_lines_remove_first(state->pending);
            state->failure_delivered = true;
            tsc_promise_reject_in_place(promise, state->failure);
        }
        while (state->pending->len > 0) {
            tsc_promise_t* promise = TSC_ARR(tsc_promise_t*, state->pending, 0);
            tsc_fs_file_handle_read_lines_remove_first(state->pending);
            tsc_promise_fulfill_in_place(
                promise,
                tsc_iterator_result(tsc_value_undefined(), true)
            );
        }
        return;
    }
    if (!state->loaded || state->closed) return;
    while (state->pending->len > 0) {
        tsc_str_t* line = NULL;
        tsc_promise_t* promise = TSC_ARR(tsc_promise_t*, state->pending, 0);
        tsc_fs_file_handle_read_lines_remove_first(state->pending);
        if (tsc_fs_file_handle_read_lines_next_value(state, &line)) {
            tsc_promise_fulfill_in_place(
                promise,
                tsc_iterator_result(tsc_value_string(line), false)
            );
            continue;
        }
        state->done = true;
        tsc_fs_file_handle_read_lines_auto_close(state);
        tsc_fs_file_handle_read_lines_emit_close(state);
        tsc_promise_fulfill_in_place(
            promise,
            tsc_iterator_result(tsc_value_undefined(), true)
        );
        while (state->pending->len > 0) {
            promise = TSC_ARR(tsc_promise_t*, state->pending, 0);
            tsc_fs_file_handle_read_lines_remove_first(state->pending);
            tsc_promise_fulfill_in_place(
                promise,
                tsc_iterator_result(tsc_value_undefined(), true)
            );
        }
    }
}

static void tsc_fs_file_handle_read_lines_source_done(void* env) {
    tsc_fs_file_handle_read_lines_t* state = (tsc_fs_file_handle_read_lines_t*)env;
    if (!state || state->closed || !state->source) return;
    if (tsc_promise_is_pending(state->source)) return;
    if (tsc_promise_is_rejected(state->source)) {
        state->failed = true;
        state->failure = tsc_promise_reason(state->source);
        tsc_fs_file_handle_read_lines_auto_close(state);
        tsc_fs_file_handle_read_lines_emit_close(state);
    } else if (tsc_promise_is_fulfilled(state->source)) {
        tsc_value_t value = tsc_promise_value(state->source);
        if (!value_is_box(value) || value_tag(value) != TSC_VALUE_TAG_STRING) {
            state->failed = true;
            state->failure = tsc_value_string(tsc_str_from_cstr(
                "fs.promises.FileHandle.readLines: UTF-8 read did not return a string"
            ));
            tsc_fs_file_handle_read_lines_auto_close(state);
            tsc_fs_file_handle_read_lines_emit_close(state);
        } else {
            state->content = tsc_value_as_string(value);
            state->loaded = true;
        }
    }
    tsc_fs_file_handle_read_lines_drain(state);
}

static tsc_value_t tsc_fs_file_handle_read_lines_next(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_fs_file_handle_read_lines_t* state = (tsc_fs_file_handle_read_lines_t*)env;
    if (!state || state->closed || state->done) {
        return tsc_value_promise(tsc_promise_resolve(
            tsc_iterator_result(tsc_value_undefined(), true)
        ));
    }
    if (state->failed) {
        if (!state->failure_delivered) {
            state->failure_delivered = true;
            return tsc_value_promise(tsc_promise_reject(state->failure));
        }
        return tsc_value_promise(tsc_promise_resolve(
            tsc_iterator_result(tsc_value_undefined(), true)
        ));
    }
    if (!state->loaded) {
        tsc_promise_t* promise = tsc_promise_pending();
        tsc_array_push_raw(state->pending, &promise);
        return tsc_value_promise(promise);
    }
    tsc_str_t* line = NULL;
    if (tsc_fs_file_handle_read_lines_next_value(state, &line)) {
        return tsc_value_promise(tsc_promise_resolve(
            tsc_iterator_result(tsc_value_string(line), false)
        ));
    }
    state->done = true;
    tsc_fs_file_handle_read_lines_auto_close(state);
    tsc_fs_file_handle_read_lines_emit_close(state);
    return tsc_value_promise(tsc_promise_resolve(
        tsc_iterator_result(tsc_value_undefined(), true)
    ));
}

static tsc_value_t tsc_fs_file_handle_read_lines_return(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    tsc_fs_file_handle_read_lines_t* state = (tsc_fs_file_handle_read_lines_t*)env;
    tsc_value_t value = args && args->len > 0 ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
    if (!state) {
        return tsc_value_promise(tsc_promise_resolve(
            tsc_iterator_result(value, true)
        ));
    }
    state->closed = true;
    state->done = true;
    tsc_fs_file_handle_read_lines_auto_close(state);
    tsc_fs_file_handle_read_lines_emit_close(state);
    while (state->pending->len > 0) {
        tsc_promise_t* promise = TSC_ARR(tsc_promise_t*, state->pending, 0);
        tsc_fs_file_handle_read_lines_remove_first(state->pending);
        tsc_promise_fulfill_in_place(
            promise,
            tsc_iterator_result(tsc_value_undefined(), true)
        );
    }
    return tsc_value_promise(tsc_promise_resolve(
        tsc_iterator_result(value, true)
    ));
}

static tsc_value_t tsc_fs_file_handle_read_lines_async_iterator(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_fs_file_handle_read_lines_t* state = (tsc_fs_file_handle_read_lines_t*)env;
    return state ? state->iterator : tsc_value_undefined();
}

static bool tsc_fs_file_handle_read_lines_options(
    tsc_value_t options,
    tsc_value_t* signal_out,
    bool* position_is_set_out,
    int64_t* position_out,
    size_t* max_len_out,
    tsc_str_t** encoding_out,
    bool* auto_close_out,
    bool* emit_close_out,
    size_t* high_water_mark_out
) {
    if (signal_out) *signal_out = tsc_value_undefined();
    if (position_is_set_out) *position_is_set_out = false;
    if (position_out) *position_out = 0;
    if (max_len_out) *max_len_out = 0;
    if (encoding_out) *encoding_out = NULL;
    if (auto_close_out) *auto_close_out = true;
    if (emit_close_out) *emit_close_out = true;
    if (high_water_mark_out) *high_water_mark_out = TSC_UV_READ_CHUNK;
    if (tsc_value_is_nullish(options)) return true;
    if (!value_is_box(options) || value_tag(options) != TSC_VALUE_TAG_OBJECT) {
        tsc_throw_str(tsc_str_from_cstr(
            "fs.promises.FileHandle.readLines options must be an object or null"
        ));
        return false;
    }
    tsc_value_t auto_close = tsc_value_get_prop(options, tsc_str_from_lit("autoClose", 9));
    if (auto_close_out && !tsc_value_is_nullish(auto_close)) {
        *auto_close_out = tsc_value_as_bool(auto_close);
    }
    tsc_value_t emit_close = tsc_value_get_prop(options, tsc_str_from_lit("emitClose", 9));
    if (emit_close_out && !tsc_value_is_nullish(emit_close)) {
        *emit_close_out = tsc_value_as_bool(emit_close);
    }
    tsc_value_t high_water_mark = tsc_value_get_prop(options, tsc_str_from_lit("highWaterMark", 13));
    if (!tsc_value_is_nullish(high_water_mark)) {
        if (!tsc_value_number_is_safe_integer(high_water_mark) || tsc_value_as_num(high_water_mark) < 0.0) {
            tsc_throw_str(tsc_str_from_cstr(
                "fs.promises.FileHandle.readLines highWaterMark must be a non-negative safe integer"
            ));
            return false;
        }
        if (high_water_mark_out) *high_water_mark_out = (size_t)tsc_value_as_num(high_water_mark);
    }
    tsc_value_t encoding = tsc_value_get_prop(options, tsc_str_from_lit("encoding", 8));
    if (!tsc_value_is_nullish(encoding)) {
        if (!value_is_box(encoding) || value_tag(encoding) != TSC_VALUE_TAG_STRING ||
            (!str_lit_eq(tsc_value_as_string(encoding), "utf8") &&
             !str_lit_eq(tsc_value_as_string(encoding), "utf-8") &&
             !str_lit_eq(tsc_value_as_string(encoding), "hex") &&
             !str_lit_eq(tsc_value_as_string(encoding), "base64") &&
             !buffer_encoding_is_latin1(tsc_value_as_string(encoding)) &&
             !buffer_encoding_is_ascii(tsc_value_as_string(encoding)))) {
            tsc_throw_str(tsc_str_from_cstr(
                "fs.promises.FileHandle.readLines encoding must be UTF-8, ASCII, Latin-1, binary, hex, base64, or null"
            ));
            return false;
        }
        if (encoding_out) *encoding_out = tsc_value_as_string(encoding);
    }
    tsc_value_t signal = tsc_value_get_prop(options, tsc_str_from_lit("signal", 6));
    if (signal_out && !tsc_value_is_nullish(signal)) *signal_out = signal;

    tsc_value_t start_value = tsc_value_get_prop(options, tsc_str_from_lit("start", 5));
    tsc_value_t end_value = tsc_value_get_prop(options, tsc_str_from_lit("end", 3));
    bool has_start = !tsc_value_is_nullish(start_value);
    bool has_end = !tsc_value_is_nullish(end_value);
    int64_t start = 0;
    int64_t end = 0;
    if (has_start) {
        if (!tsc_value_number_is_safe_integer(start_value) || tsc_value_as_num(start_value) < 0.0) {
            tsc_throw_str(tsc_str_from_cstr(
                "fs.promises.FileHandle.readLines start must be a non-negative safe integer"
            ));
            return false;
        }
        start = (int64_t)tsc_value_as_num(start_value);
    }
    if (has_end) {
        if (!tsc_value_number_is_safe_integer(end_value) || tsc_value_as_num(end_value) < 0.0) {
            tsc_throw_str(tsc_str_from_cstr(
                "fs.promises.FileHandle.readLines end must be a non-negative safe integer"
            ));
            return false;
        }
        end = (int64_t)tsc_value_as_num(end_value);
    }
    if (has_start && has_end && end < start) {
        tsc_throw_str(tsc_str_from_cstr(
            "fs.promises.FileHandle.readLines end must be greater than or equal to start"
        ));
        return false;
    }
    if (has_start || has_end) {
        if (position_is_set_out) *position_is_set_out = true;
        if (position_out) *position_out = start;
        if (max_len_out && has_end) *max_len_out = (size_t)(end - start + 1);
    }

    return true;
}

static tsc_value_t tsc_fs_file_handle_read_lines_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_value_t options = args && args->len > 0 ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
    tsc_value_t signal = tsc_value_undefined();
    bool position_is_set = false;
    int64_t position = 0;
    size_t max_len = 0;
    tsc_str_t* encoding = NULL;
    bool auto_close = true;
    bool emit_close = true;
    size_t high_water_mark = TSC_UV_READ_CHUNK;
    if (!tsc_fs_file_handle_read_lines_options(
        options,
        &signal,
        &position_is_set,
        &position,
        &max_len,
        &encoding,
        &auto_close,
        &emit_close,
        &high_water_mark
    )) return tsc_value_undefined();

    tsc_fs_file_handle_read_lines_t* state =
        (tsc_fs_file_handle_read_lines_t*)TSC_GC_MALLOC(sizeof(tsc_fs_file_handle_read_lines_t));
    memset(state, 0, sizeof(*state));
    state->handle = (tsc_fs_file_handle_t*)env;
    state->auto_close = auto_close;
    state->emit_close = emit_close;
    state->pending = tsc_array_new(sizeof(tsc_promise_t*), 2);
    state->failure = tsc_value_undefined();

    tsc_object_t* iterator = tsc_object_new();
    state->iterator = tsc_value_object(iterator);
    state->event.emitter = tsc_event_emitter_new();
    state->event.object = iterator;
    state->event.value = state->iterator;
    tsc_child_add_event_methods(iterator, &state->event);
    tsc_object_set(iterator, tsc_str_from_lit("next", 4), tsc_value_function_builtin_named(
        tsc_fs_file_handle_read_lines_next,
        state,
        0.0,
        tsc_str_from_lit("next", 4)
    ));
    tsc_object_set(iterator, tsc_str_from_lit("return", 6), tsc_value_function_builtin_named(
        tsc_fs_file_handle_read_lines_return,
        state,
        0.0,
        tsc_str_from_lit("return", 6)
    ));
    tsc_value_set_symbol_prop(
        state->iterator,
        tsc_symbol_async_iterator(),
        tsc_value_function_builtin_named(
            tsc_fs_file_handle_read_lines_async_iterator,
            state,
            0.0,
            tsc_str_from_lit("[Symbol.asyncIterator]", 22)
        )
    );

    tsc_object_t* read_options = tsc_object_new();
    tsc_object_set(read_options, tsc_str_from_lit("encoding", 8), tsc_value_string(
        encoding ? encoding : tsc_str_from_lit("utf8", 4)
    ));
    tsc_value_t read_options_value = tsc_value_object(read_options);
    tsc_array_t* read_args = tsc_array_new(sizeof(tsc_value_t), 1);
    tsc_array_push_raw(read_args, &read_options_value);
    state->source = tsc_fs_file_handle_read_file_start(
        (tsc_fs_file_handle_t*)env,
        this_arg,
        read_args,
        signal,
        position_is_set,
        position,
        max_len,
        true,
        true,
        high_water_mark
    );
    if (!state->source) {
        state->failed = true;
        state->failure = tsc_value_string(tsc_str_from_cstr(
            "fs.promises.FileHandle.readLines: could not start UTF-8 read"
        ));
    } else if (tsc_promise_is_pending(state->source)) {
        tsc_promise_add_callback(state->source, tsc_fs_file_handle_read_lines_source_done, state);
    } else {
        tsc_queue_microtask(tsc_fs_file_handle_read_lines_source_done, state);
    }
    return state->iterator;
}

typedef struct tsc_fs_write_file_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    int fd;
    const tsc_str_t* string_data;
    const tsc_buffer_t* buffer_data;
    const uint8_t* bytes;
    size_t len;
    size_t offset;
    tsc_uv_buf_t write_buf;
    bool append;
    bool exclusive;
    bool flush;
    bool flush_done;
    double file_mode;
    tsc_value_t signal;
    void* signal_root;
    tsc_value_t opened_options;
    void* opened_options_root;
    bool aborted;
    bool req_pending;
    tsc_str_t* error;
    struct tsc_fs_write_file_async* next;
} tsc_fs_write_file_async_t;

static tsc_fs_write_file_async_t* g_tsc_fs_write_file_async = NULL;

static void tsc_fs_write_file_async_remove(tsc_fs_write_file_async_t* task) {
    tsc_fs_write_file_async_t** cursor = &g_tsc_fs_write_file_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_write_file_async_finish(tsc_fs_write_file_async_t* task, bool success) {
    if (!task->aborted) {
        if (success) {
            tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
        } else {
            tsc_promise_reject_in_place(
                task->promise,
                tsc_value_string(task->error ? task->error : tsc_str_from_cstr("fs.writeFileSync: could not write file"))
            );
        }
    }
    free(task->path);
    tsc_fs_write_file_async_remove(task);
}

static void tsc_fs_write_file_async_abort(void* env) {
    tsc_fs_write_file_async_t* task = (tsc_fs_write_file_async_t*)env;
    if (!task || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    }
}

static void tsc_fs_write_file_async_close_cb(tsc_uv_fs_t* req);
static void tsc_fs_write_file_async_fsync_cb(tsc_uv_fs_t* req);

static void tsc_fs_write_file_async_close_or_finish(tsc_fs_write_file_async_t* task, bool success) {
    if (success && task->flush && !task->flush_done && !task->aborted) {
        task->flush_done = true;
        int flush_rc = uv_fs_fsync(g_tsc_fs_uv_loop, &task->req, task->fd, tsc_fs_write_file_async_fsync_cb);
        if (flush_rc < 0) {
            task->req_pending = false;
            uv_fs_req_cleanup(&task->req);
            task->error = tsc_str_from_cstr("fs.writeFileSync: could not flush file");
            tsc_fs_write_file_async_close_or_finish(task, false);
        } else {
            task->req_pending = true;
        }
        return;
    }
    int rc = uv_fs_close(g_tsc_fs_uv_loop, &task->req, task->fd, tsc_fs_write_file_async_close_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        if (success) task->error = tsc_str_from_cstr("fs.writeFileSync: could not close file");
        tsc_fs_write_file_async_finish(task, false);
    } else {
        task->req_pending = true;
    }
}

static void tsc_fs_write_file_async_close_cb(tsc_uv_fs_t* req) {
    tsc_fs_write_file_async_t* task = (tsc_fs_write_file_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.writeFileSync: could not close file");
        tsc_fs_write_file_async_finish(task, false);
        return;
    }
    tsc_fs_write_file_async_finish(task, task->error == NULL);
}

static void tsc_fs_write_file_async_fsync_cb(tsc_uv_fs_t* req) {
    tsc_fs_write_file_async_t* task = (tsc_fs_write_file_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.writeFileSync: could not flush file");
        tsc_fs_write_file_async_close_or_finish(task, false);
        return;
    }
    tsc_fs_write_file_async_close_or_finish(task, true);
}

static void tsc_fs_write_file_async_write_cb(tsc_uv_fs_t* req);

static void tsc_fs_write_file_async_write_next(tsc_fs_write_file_async_t* task) {
    if (task->aborted) {
        tsc_fs_write_file_async_close_or_finish(task, false);
        return;
    }
    if (task->offset == task->len) {
        tsc_fs_write_file_async_close_or_finish(task, true);
        return;
    }
    task->write_buf.base = (char*)task->bytes + task->offset;
    task->write_buf.len = task->len - task->offset;
    int rc = uv_fs_write(
        g_tsc_fs_uv_loop,
        &task->req,
        task->fd,
        &task->write_buf,
        1,
        task->append ? -1 : (int64_t)task->offset,
        tsc_fs_write_file_async_write_cb
    );
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr("fs.writeFileSync: could not write file");
        tsc_fs_write_file_async_close_or_finish(task, false);
    } else {
        task->req_pending = true;
    }
}

static void tsc_fs_write_file_async_write_cb(tsc_uv_fs_t* req) {
    tsc_fs_write_file_async_t* task = (tsc_fs_write_file_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (task->aborted) {
        tsc_fs_write_file_async_close_or_finish(task, false);
        return;
    }
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.writeFileSync: could not write file");
        tsc_fs_write_file_async_close_or_finish(task, false);
        return;
    }
    if (result == 0) {
        task->error = tsc_str_from_cstr("fs.writeFileSync: could not write file");
        tsc_fs_write_file_async_close_or_finish(task, false);
        return;
    }
    task->offset += (size_t)result;
    tsc_fs_write_file_async_write_next(task);
}

static void tsc_fs_write_file_async_open_cb(tsc_uv_fs_t* req) {
    tsc_fs_write_file_async_t* task = (tsc_fs_write_file_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        if (task->exclusive && access(task->path, F_OK) == 0) {
            task->error = tsc_str_from_cstr("fs.writeFileSync: file already exists");
        } else {
            task->error = tsc_str_from_cstr("fs.writeFileSync: could not open");
        }
        tsc_fs_write_file_async_finish(task, false);
        return;
    }
    task->fd = (int)result;
    if(!tsc_value_is_undefined(task->opened_options)) {
        TSC_TRY_FRAME(frame);tsc_try_push(&frame);
        if(setjmp(frame.jb)==0) {
            task->signal=tsc_value_get_prop(task->opened_options,tsc_str_from_lit("signal",6));task->signal_root=tsc_value_gc_root(task->signal);
            (void)tsc_value_get_prop(task->opened_options,tsc_str_from_lit("encoding",8));
            tsc_try_pop();
            if(tsc_abort_signal_is_aborted(task->signal)){task->aborted=true;tsc_promise_reject_in_place(task->promise,tsc_value_get_prop(task->signal,tsc_str_from_lit("reason",6)));}
            else tsc_abort_signal_add_callback(task->signal,tsc_fs_write_file_async_abort,task);
        } else {task->aborted=true;tsc_promise_reject_in_place(task->promise,tsc_current_error_value());}
    }
    if (task->aborted) {
        tsc_fs_write_file_async_close_or_finish(task, false);
        return;
    }
    tsc_fs_write_file_async_write_next(task);
}

static tsc_promise_t* tsc_fs_promises_write_file_async(
    const tsc_str_t* path,
    const uint8_t* bytes,
    size_t len,
    const tsc_str_t* string_data,
    const tsc_buffer_t* buffer_data,
    int flags,
    double file_mode,
    bool flush,
    tsc_value_t signal,
    tsc_value_t opened_options
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_write_file_async_t* task = (tsc_fs_write_file_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_write_file_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->fd = -1;
    task->string_data = string_data;
    task->buffer_data = buffer_data;
    task->bytes = bytes;
    task->len = len;
    task->append = (flags & O_APPEND) != 0;
    task->exclusive = (flags & O_EXCL) != 0;
    task->flush = flush;
    task->file_mode = file_mode;
    task->signal = signal;
    task->signal_root=tsc_value_gc_root(signal);
    task->opened_options=opened_options;
    task->opened_options_root=tsc_value_gc_root(opened_options);
    task->next = g_tsc_fs_write_file_async;
    g_tsc_fs_write_file_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();

    mode_t mode = (isnan(file_mode) || isinf(file_mode) || file_mode < 0.0)
        ? (mode_t)0666
        : (mode_t)file_mode;
    int rc = uv_fs_open(g_tsc_fs_uv_loop, &task->req, task->path, flags, mode, tsc_fs_write_file_async_open_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr("fs.writeFileSync: could not open");
        tsc_fs_write_file_async_finish(task, false);
    } else {
        task->req_pending = true;
        if(tsc_value_is_undefined(opened_options))tsc_abort_signal_add_callback(signal, tsc_fs_write_file_async_abort, task);
    }
    return promise;
}

tsc_promise_t* tsc_fs_promises_write_file_string_async(
    const tsc_str_t* path,
    const tsc_str_t* data,
    bool append,
    bool exclusive,
    bool update,
    double file_mode,
    bool flush,
    tsc_value_t signal
) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_write_file_async(path, (const uint8_t*)data->data, data->len, data, NULL, fs_write_mode_flags(append, exclusive, update), file_mode, flush, signal,tsc_value_undefined());
}

tsc_promise_t* tsc_fs_promises_write_file_buffer_async(
    const tsc_str_t* path,
    const tsc_buffer_t* data,
    bool append,
    bool exclusive,
    bool update,
    double file_mode,
    bool flush,
    tsc_value_t signal
) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_write_file_async(path, data->data, data->len, NULL, data, fs_write_mode_flags(append, exclusive, update), file_mode, flush, signal,tsc_value_undefined());
}

tsc_promise_t* tsc_fs_promises_write_file_buffer_flags_async(const tsc_str_t* path,const tsc_buffer_t* data,int flags,double mode,bool flush,tsc_value_t signal,tsc_value_t opened_options) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_write_file_async(path,data->data,data->len,NULL,data,flags,mode,flush,signal,opened_options);
}

tsc_fs_dirent_t* fs_dirent_from_uv(const char* dir_path, const char* name, int type);
static tsc_value_t tsc_fs_dirent_value(tsc_fs_dirent_t* ent,const tsc_str_t* encoding);

typedef struct tsc_fs_readdir_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    tsc_array_t* entries;
    bool want_buffer;
    bool want_dirents;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    tsc_str_t* result_encoding;
    tsc_str_t* error;
    struct tsc_fs_readdir_async* next;
} tsc_fs_readdir_async_t;

static tsc_fs_readdir_async_t* g_tsc_fs_readdir_async = NULL;

static void tsc_fs_readdir_async_remove(tsc_fs_readdir_async_t* task) {
    tsc_fs_readdir_async_t** cursor = &g_tsc_fs_readdir_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_readdir_async_finish(tsc_fs_readdir_async_t* task, bool success) {
    if (!task->aborted) {
        if (success) {
            if (task->want_dirents) tsc_fs_dirents_encode_names(task->entries, task->result_encoding);
            else if (task->result_encoding) tsc_fs_readdir_encode_names(task->entries, task->result_encoding);
            tsc_promise_fulfill_in_place(task->promise, tsc_fs_native_entries_value(task->entries,task->want_buffer,task->want_dirents));
        } else {
            tsc_promise_reject_in_place(
                task->promise,
                tsc_value_string(task->error ? task->error : tsc_str_from_cstr("fs.readdirSync: could not open dir"))
            );
        }
    }
    free(task->path);
    tsc_fs_readdir_async_remove(task);
}

static void tsc_fs_readdir_async_abort(void* env) {
    tsc_fs_readdir_async_t* task = (tsc_fs_readdir_async_t*)env;
    if (!task || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    }
}

static void tsc_fs_readdir_async_scandir_cb(tsc_uv_fs_t* req) {
    tsc_fs_readdir_async_t* task = (tsc_fs_readdir_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    if (task->aborted) {
        uv_fs_req_cleanup(req);
        tsc_fs_readdir_async_finish(task, false);
        return;
    }
    if (result < 0) {
        uv_fs_req_cleanup(req);
        task->error = tsc_str_from_cstr("fs.readdirSync: could not open dir");
        tsc_fs_readdir_async_finish(task, false);
        return;
    }

    tsc_uv_dirent_t ent;
    while (uv_fs_scandir_next(req, &ent) == 0) {
        if (!ent.name) continue;
        if (task->want_dirents) {
            tsc_fs_dirent_t* value = fs_dirent_from_uv(task->path, ent.name, ent.type);
            tsc_value_t boxed=tsc_fs_dirent_value(value,NULL);tsc_array_push_raw(task->entries, &boxed);
        } else if (task->want_buffer) {
            tsc_str_t* name = tsc_str_from_cstr(ent.name);
            tsc_buffer_t* value = tsc_buffer_from_str(name, NULL);
            tsc_array_push_raw(task->entries, &value);
        } else {
            tsc_str_t* name = tsc_str_from_cstr(ent.name);
            tsc_array_push_raw(task->entries, &name);
        }
    }
    uv_fs_req_cleanup(req);
    tsc_fs_readdir_async_finish(task, true);
}

static tsc_promise_t* tsc_fs_promises_readdir_options_async(
    const tsc_str_t* path,
    bool want_buffer,
    bool want_dirents,
    tsc_str_t* result_encoding,
    tsc_value_t signal
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_readdir_async_t* task = (tsc_fs_readdir_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_readdir_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->want_buffer = want_buffer;
    task->want_dirents = want_dirents;
    task->signal = signal;
    task->result_encoding = result_encoding;
    task->entries = tsc_array_new(
        want_dirents ? sizeof(tsc_value_t) : want_buffer ? sizeof(tsc_buffer_t*) : sizeof(tsc_str_t*),
        16
    );
    if(want_dirents)tsc_array_use_value_storage(task->entries);
    task->next = g_tsc_fs_readdir_async;
    g_tsc_fs_readdir_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_scandir(g_tsc_fs_uv_loop, &task->req, task->path, 0, tsc_fs_readdir_async_scandir_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr("fs.readdirSync: could not open dir");
        tsc_fs_readdir_async_finish(task, false);
    } else {
        task->req_pending = true;
        tsc_abort_signal_add_callback(signal, tsc_fs_readdir_async_abort, task);
    }
    return promise;
}

tsc_promise_t* tsc_fs_promises_readdir_async(const tsc_str_t* path, bool want_buffer, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_readdir_options_async(path, want_buffer, false, NULL, signal);
}

tsc_promise_t* tsc_fs_promises_readdir_encoded_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_readdir_options_async(path, false, false, encoding, signal);
}

tsc_promise_t* tsc_fs_promises_readdir_dirents_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_readdir_options_async(path, false, true, encoding, signal);
}

typedef struct tsc_fs_readdir_recursive_work {
    char* path;
    char* relative;
    struct tsc_fs_readdir_recursive_work* next;
} tsc_fs_readdir_recursive_work_t;

typedef struct tsc_fs_readdir_recursive_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    bool want_buffer;
    bool want_dirents;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    tsc_str_t* result_encoding;
    tsc_array_t* entries;
    tsc_fs_readdir_recursive_work_t* work;
    char* current_path;
    char* current_relative;
    struct tsc_fs_readdir_recursive_async* next;
} tsc_fs_readdir_recursive_async_t;

static tsc_fs_readdir_recursive_async_t* g_tsc_fs_readdir_recursive_async = NULL;

static void tsc_fs_readdir_recursive_async_remove(tsc_fs_readdir_recursive_async_t* task) {
    tsc_fs_readdir_recursive_async_t** cursor = &g_tsc_fs_readdir_recursive_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_readdir_recursive_work_clear(tsc_fs_readdir_recursive_async_t* task) {
    while (task->work) {
        tsc_fs_readdir_recursive_work_t* item = task->work;
        task->work = item->next;
        free(item->path);
        free(item->relative);
        free(item);
    }
}

static void tsc_fs_readdir_recursive_async_finish(tsc_fs_readdir_recursive_async_t* task, bool success) {
    if (!task->aborted) {
        if (success) {
            if (task->want_dirents) tsc_fs_dirents_encode_names(task->entries, task->result_encoding);
            else if (task->result_encoding) tsc_fs_readdir_encode_names(task->entries, task->result_encoding);
            tsc_promise_fulfill_in_place(task->promise, tsc_fs_native_entries_value(task->entries,task->want_buffer,task->want_dirents));
        } else {
            tsc_promise_reject_in_place(
                task->promise,
                tsc_value_string(tsc_str_from_cstr("fs.readdirSync: could not open dir"))
            );
        }
    }
    free(task->current_path);
    free(task->current_relative);
    tsc_fs_readdir_recursive_work_clear(task);
    tsc_fs_readdir_recursive_async_remove(task);
}

static void tsc_fs_readdir_recursive_async_abort(void* env) {
    tsc_fs_readdir_recursive_async_t* task = (tsc_fs_readdir_recursive_async_t*)env;
    if (!task || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    }
}

static bool tsc_fs_readdir_recursive_push_work(
    tsc_fs_readdir_recursive_work_t** work,
    char* path,
    char* relative
) {
    tsc_fs_readdir_recursive_work_t* item = (tsc_fs_readdir_recursive_work_t*)malloc(sizeof(tsc_fs_readdir_recursive_work_t));
    if (!item) return false;
    item->path = path;
    item->relative = relative;
    item->next = *work;
    *work = item;
    return true;
}

static void tsc_fs_readdir_recursive_async_start_next(tsc_fs_readdir_recursive_async_t* task);

static void tsc_fs_readdir_recursive_async_release_current(tsc_fs_readdir_recursive_async_t* task) {
    free(task->current_path);
    free(task->current_relative);
    task->current_path = NULL;
    task->current_relative = NULL;
}

static void tsc_fs_readdir_recursive_async_scandir_cb(tsc_uv_fs_t* req) {
    tsc_fs_readdir_recursive_async_t* task = (tsc_fs_readdir_recursive_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    if (task->aborted) {
        uv_fs_req_cleanup(req);
        tsc_fs_readdir_recursive_async_finish(task, false);
        return;
    }
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_readdir_recursive_async_finish(task, false);
        return;
    }

    tsc_fs_readdir_recursive_work_t* child_directories = NULL;
    tsc_uv_dirent_t ent;
    while (uv_fs_scandir_next(req, &ent) == 0) {
        if (!ent.name || strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) continue;
        char* child_relative = task->current_relative[0] == '\0'
            ? strdup(ent.name)
            : fs_join_path_cstr(task->current_relative, ent.name);
        char* child_path = fs_join_path_cstr(task->current_path, ent.name);
        if (!child_relative || !child_path) {
            free(child_relative);
            free(child_path);
            uv_fs_req_cleanup(req);
            while (child_directories) {
                tsc_fs_readdir_recursive_work_t* item = child_directories;
                child_directories = item->next;
                free(item->path);
                free(item->relative);
                free(item);
            }
            tsc_fs_readdir_recursive_async_finish(task, false);
            return;
        }

        tsc_fs_dirent_t* dirent = NULL;
        if (task->want_dirents) {
            dirent = fs_dirent_from_uv(task->current_path, ent.name, ent.type);
            tsc_value_t boxed=tsc_fs_dirent_value(dirent,NULL);tsc_array_push_raw(task->entries, &boxed);
        } else if (task->want_buffer) {
            tsc_str_t* child_name = tsc_str_from_cstr(child_relative);
            tsc_buffer_t* child_buffer = tsc_buffer_from_str(child_name, NULL);
            tsc_array_push_raw(task->entries, &child_buffer);
        } else {
            tsc_str_t* child_name = tsc_str_from_cstr(child_relative);
            tsc_array_push_raw(task->entries, &child_name);
        }

        bool descend = ent.type == TSC_UV_DIRENT_DIR;
        if (task->want_dirents && dirent) descend = (dirent && dirent->is_directory);
        if (descend) {
            if (!tsc_fs_readdir_recursive_push_work(&child_directories, child_path, child_relative)) {
                free(child_path);
                free(child_relative);
                uv_fs_req_cleanup(req);
                while (child_directories) {
                    tsc_fs_readdir_recursive_work_t* item = child_directories;
                    child_directories = item->next;
                    free(item->path);
                    free(item->relative);
                    free(item);
                }
                tsc_fs_readdir_recursive_async_finish(task, false);
                return;
            }
            child_path = NULL;
            child_relative = NULL;
        }
        free(child_path);
        free(child_relative);
    }
    uv_fs_req_cleanup(req);
    /* Reverse the scan-order directory list onto the work stack so traversal
     * remains depth-first in the same order as the synchronous helper. */
    while (child_directories) {
        tsc_fs_readdir_recursive_work_t* item = child_directories;
        child_directories = item->next;
        item->next = task->work;
        task->work = item;
    }
    tsc_fs_readdir_recursive_async_release_current(task);
    tsc_fs_readdir_recursive_async_start_next(task);
}

static void tsc_fs_readdir_recursive_async_start_next(tsc_fs_readdir_recursive_async_t* task) {
    if (task->aborted) {
        tsc_fs_readdir_recursive_async_finish(task, false);
        return;
    }
    if (task->current_path != NULL) return;
    tsc_fs_readdir_recursive_work_t* item = task->work;
    if (!item) {
        tsc_fs_readdir_recursive_async_finish(task, true);
        return;
    }
    task->work = item->next;
    task->current_path = item->path;
    task->current_relative = item->relative;
    free(item);
    int rc = uv_fs_scandir(
        g_tsc_fs_uv_loop,
        &task->req,
        task->current_path,
        0,
        tsc_fs_readdir_recursive_async_scandir_cb
    );
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_fs_readdir_recursive_async_finish(task, false);
    } else {
        task->req_pending = true;
    }
}

static tsc_promise_t* tsc_fs_promises_readdir_recursive_options_async(
    const tsc_str_t* path,
    bool want_buffer,
    bool want_dirents,
    tsc_str_t* result_encoding,
    tsc_value_t signal
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_readdir_recursive_async_t* task = (tsc_fs_readdir_recursive_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_readdir_recursive_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->want_buffer = want_buffer;
    task->want_dirents = want_dirents;
    task->signal = signal;
    task->result_encoding = result_encoding;
    task->entries = tsc_array_new(
        want_dirents ? sizeof(tsc_value_t) : want_buffer ? sizeof(tsc_buffer_t*) : sizeof(tsc_str_t*),
        16
    );
    if(want_dirents)tsc_array_use_value_storage(task->entries);
    task->next = g_tsc_fs_readdir_recursive_async;
    g_tsc_fs_readdir_recursive_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    char* root = cstr_dup(path);
    char* relative = strdup("");
    if (!root || !relative || !tsc_fs_readdir_recursive_push_work(&task->work, root, relative)) {
        free(root);
        free(relative);
        tsc_fs_readdir_recursive_async_finish(task, false);
        return promise;
    }
    tsc_abort_signal_add_callback(signal, tsc_fs_readdir_recursive_async_abort, task);
    tsc_fs_readdir_recursive_async_start_next(task);
    return promise;
}

tsc_promise_t* tsc_fs_promises_readdir_recursive_async(const tsc_str_t* path, bool want_buffer, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_readdir_recursive_options_async(path, want_buffer, false, NULL, signal);
}

tsc_promise_t* tsc_fs_promises_readdir_recursive_encoded_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_readdir_recursive_options_async(path, false, false, encoding, signal);
}

tsc_promise_t* tsc_fs_promises_readdir_recursive_dirents_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_readdir_recursive_options_async(path, false, true, encoding, signal);
}

typedef struct tsc_fs_access_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    int mode;
    tsc_str_t* error;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    struct tsc_fs_access_async* next;
} tsc_fs_access_async_t;

static tsc_fs_access_async_t* g_tsc_fs_access_async = NULL;

static void tsc_fs_access_async_remove(tsc_fs_access_async_t* task) {
    tsc_fs_access_async_t** cursor = &g_tsc_fs_access_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_access_async_finish(tsc_fs_access_async_t* task, bool success) {
    if (!task->aborted) {
        if (success) {
            tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
        } else {
            tsc_promise_reject_in_place(
                task->promise,
                tsc_value_string(task->error ? task->error : tsc_str_from_cstr("fs.access: path is not accessible"))
            );
        }
    }
    free(task->path);
    tsc_fs_access_async_remove(task);
}

static void tsc_fs_access_async_abort(void* env) {
    tsc_fs_access_async_t* task = (tsc_fs_access_async_t*)env;
    if (!task || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    }
}

static void tsc_fs_access_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_access_async_t* task = (tsc_fs_access_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (task->aborted) {
        tsc_fs_access_async_finish(task, false);
        return;
    }
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.access: path is not accessible");
        tsc_fs_access_async_finish(task, false);
        return;
    }
    tsc_fs_access_async_finish(task, true);
}

tsc_promise_t* tsc_fs_promises_access_async(const tsc_str_t* path, double mode, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_access_async_t* task = (tsc_fs_access_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_access_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->mode = isnan(mode) ? F_OK : (int)mode;
    task->signal = signal;
    task->next = g_tsc_fs_access_async;
    g_tsc_fs_access_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_access(g_tsc_fs_uv_loop, &task->req, task->path, task->mode, tsc_fs_access_async_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr("fs.access: path is not accessible");
        tsc_fs_access_async_finish(task, false);
    } else {
        task->req_pending = true;
        tsc_abort_signal_add_callback(signal, tsc_fs_access_async_abort, task);
    }
    return promise;
}

typedef struct tsc_fs_stats_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    bool throw_if_no_entry;
    bool lstat;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    struct tsc_fs_stats_libuv_async* next;
} tsc_fs_stats_libuv_async_t;

static tsc_fs_stats_libuv_async_t* g_tsc_fs_stats_libuv_async = NULL;

static void tsc_fs_stats_libuv_remove(tsc_fs_stats_libuv_async_t* task) {
    tsc_fs_stats_libuv_async_t** cursor = &g_tsc_fs_stats_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_stats_libuv_finish(
    tsc_fs_stats_libuv_async_t* task,
    tsc_fs_stats_t* stats,
    tsc_str_t* error
) {
    if (!task->aborted) {
        if (error) {
            tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
        } else {
            tsc_promise_fulfill_in_place(task->promise, stats?tsc_value_fs_stats(stats):tsc_value_undefined());
        }
    }
    free(task->path);
    tsc_fs_stats_libuv_remove(task);
}

static void tsc_fs_stats_libuv_abort(void* env) {
    tsc_fs_stats_libuv_async_t* task = (tsc_fs_stats_libuv_async_t*)env;
    if (!task || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    }
}

static void tsc_fs_stats_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_stats_libuv_async_t* task = (tsc_fs_stats_libuv_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    if (task->aborted) {
        uv_fs_req_cleanup(req);
        tsc_fs_stats_libuv_finish(task, NULL, NULL);
        return;
    }
    if (result < 0) {
        bool missing = result == -ENOENT || result == -ENOTDIR;
        uv_fs_req_cleanup(req);
        if (!task->throw_if_no_entry && missing) {
            tsc_fs_stats_libuv_finish(task, NULL, NULL);
        } else {
            tsc_fs_stats_libuv_finish(
                task,
                NULL,
                tsc_str_from_cstr(task->lstat
                    ? "fs.lstatSync: could not stat path"
                    : "fs.statSync: could not stat path")
            );
        }
        return;
    }

    tsc_uv_stat_t* statbuf = uv_fs_get_statbuf(req);
    if (!statbuf) {
        uv_fs_req_cleanup(req);
        tsc_fs_stats_libuv_finish(
            task,
            NULL,
            tsc_str_from_cstr(task->lstat
                ? "fs.lstatSync: could not stat path"
                : "fs.statSync: could not stat path")
        );
        return;
    }
    tsc_fs_stats_t* stats = tsc_fs_stats_new();
    tsc_fs_stats_fill_uv(stats, statbuf);
    uv_fs_req_cleanup(req);
    tsc_fs_stats_libuv_finish(task, stats, NULL);
}

static tsc_promise_t* tsc_fs_promises_stats_libuv_async(
    const tsc_str_t* path,
    bool throw_if_no_entry,
    bool lstat,
    tsc_value_t signal
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_stats_libuv_async_t* task = (tsc_fs_stats_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_stats_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->throw_if_no_entry = throw_if_no_entry;
    task->lstat = lstat;
    task->signal = signal;
    task->next = g_tsc_fs_stats_libuv_async;
    g_tsc_fs_stats_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = lstat
        ? uv_fs_lstat(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_stats_libuv_cb)
        : uv_fs_stat(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_stats_libuv_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_fs_stats_libuv_finish(
            task,
            NULL,
            tsc_str_from_cstr(lstat
                ? "fs.lstatSync: could not stat path"
                : "fs.statSync: could not stat path")
        );
    } else {
        task->req_pending = true;
        tsc_abort_signal_add_callback(signal, tsc_fs_stats_libuv_abort, task);
    }
    return promise;
}

tsc_promise_t* tsc_fs_promises_stat_async(const tsc_str_t* path, bool throw_if_no_entry, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_stats_libuv_async(path, throw_if_no_entry, false, signal);
}

tsc_promise_t* tsc_fs_promises_lstat_async(const tsc_str_t* path, bool throw_if_no_entry, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_stats_libuv_async(path, throw_if_no_entry, true, signal);
}

typedef struct tsc_fs_statfs_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    struct tsc_fs_statfs_libuv_async* next;
} tsc_fs_statfs_libuv_async_t;

static tsc_fs_statfs_libuv_async_t* g_tsc_fs_statfs_libuv_async = NULL;

static void tsc_fs_statfs_libuv_remove(tsc_fs_statfs_libuv_async_t* task) {
    tsc_fs_statfs_libuv_async_t** cursor = &g_tsc_fs_statfs_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_statfs_libuv_finish(
    tsc_fs_statfs_libuv_async_t* task,
    tsc_value_t value,
    tsc_str_t* error
) {
    if (!task->aborted) {
        if (error) {
            tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
        } else {
            tsc_promise_fulfill_in_place(task->promise, value);
        }
    }
    free(task->path);
    tsc_fs_statfs_libuv_remove(task);
}

static void tsc_fs_statfs_libuv_abort(void* env) {
    tsc_fs_statfs_libuv_async_t* task = (tsc_fs_statfs_libuv_async_t*)env;
    if (!task || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    }
}

static void tsc_fs_statfs_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_statfs_libuv_async_t* task = (tsc_fs_statfs_libuv_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    if (task->aborted) {
        uv_fs_req_cleanup(req);
        tsc_fs_statfs_libuv_finish(task, tsc_value_undefined(), NULL);
        return;
    }
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_statfs_libuv_finish(
            task,
            tsc_value_undefined(),
            tsc_str_from_cstr("fs.statfsSync: could not statfs path")
        );
        return;
    }

    tsc_uv_statfs_t* statfs = (tsc_uv_statfs_t*)uv_fs_get_ptr(req);
    if (!statfs) {
        uv_fs_req_cleanup(req);
        tsc_fs_statfs_libuv_finish(
            task,
            tsc_value_undefined(),
            tsc_str_from_cstr("fs.statfsSync: could not statfs path")
        );
        return;
    }

    tsc_object_t* out = tsc_object_new();
    tsc_object_set(out, tsc_str_from_lit("bsize", 5), tsc_value_num((double)statfs->f_bsize));
    tsc_object_set(out, tsc_str_from_lit("frsize", 6), tsc_value_num((double)statfs->f_bsize));
    tsc_object_set(out, tsc_str_from_lit("blocks", 6), tsc_value_num((double)statfs->f_blocks));
    tsc_object_set(out, tsc_str_from_lit("bfree", 5), tsc_value_num((double)statfs->f_bfree));
    tsc_object_set(out, tsc_str_from_lit("bavail", 6), tsc_value_num((double)statfs->f_bavail));
    tsc_object_set(out, tsc_str_from_lit("files", 5), tsc_value_num((double)statfs->f_files));
    tsc_object_set(out, tsc_str_from_lit("ffree", 5), tsc_value_num((double)statfs->f_ffree));
    tsc_value_t value = tsc_value_object(out);
    uv_fs_req_cleanup(req);
    tsc_fs_statfs_libuv_finish(task, value, NULL);
}

tsc_promise_t* tsc_fs_promises_statfs_async(const tsc_str_t* path, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_statfs_libuv_async_t* task = (tsc_fs_statfs_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_statfs_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->signal = signal;
    task->next = g_tsc_fs_statfs_libuv_async;
    g_tsc_fs_statfs_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_statfs(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_statfs_libuv_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_fs_statfs_libuv_finish(
            task,
            tsc_value_undefined(),
            tsc_str_from_cstr("fs.statfsSync: could not statfs path")
        );
    } else {
        task->req_pending = true;
        tsc_abort_signal_add_callback(signal, tsc_fs_statfs_libuv_abort, task);
    }
    return promise;
}

typedef struct tsc_fs_copy_file_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* src;
    char* dest;
    int flags;
    struct tsc_fs_copy_file_libuv_async* next;
} tsc_fs_copy_file_libuv_async_t;

static tsc_fs_copy_file_libuv_async_t* g_tsc_fs_copy_file_libuv_async = NULL;

static void tsc_fs_copy_file_libuv_remove(tsc_fs_copy_file_libuv_async_t* task) {
    tsc_fs_copy_file_libuv_async_t** cursor = &g_tsc_fs_copy_file_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_copy_file_libuv_finish(tsc_fs_copy_file_libuv_async_t* task, tsc_str_t* error) {
    if (error) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    free(task->src);
    free(task->dest);
    tsc_fs_copy_file_libuv_remove(task);
}

static void tsc_fs_copy_file_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_copy_file_libuv_async_t* task = (tsc_fs_copy_file_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        if (result == -EEXIST && (task->flags & TSC_UV_FS_COPYFILE_EXCL) != 0) {
            tsc_fs_copy_file_libuv_finish(task, tsc_str_from_cstr("fs.copyFileSync: destination already exists"));
        } else if (result == -ENOENT) {
            tsc_fs_copy_file_libuv_finish(task, tsc_str_from_cstr("fs.readFileSync: could not open file"));
        } else {
            tsc_fs_copy_file_libuv_finish(task, tsc_str_from_cstr("fs.copyFileSync: could not copy file"));
        }
        return;
    }
    tsc_fs_copy_file_libuv_finish(task, NULL);
}

tsc_promise_t* tsc_fs_promises_copy_file_async(const tsc_str_t* src, const tsc_str_t* dest, double mode) {
    if (!tsc_os_text_valid(src)) return tsc_promise_reject(tsc_os_nul_error(src, "argument 'src'", TSC_OS_TEXT_PATH));
    if (!tsc_os_text_valid(dest)) return tsc_promise_reject(tsc_os_nul_error(dest, "argument 'dest'", TSC_OS_TEXT_PATH));
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_copy_file_libuv_async_t* task = (tsc_fs_copy_file_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_copy_file_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->src = cstr_dup(src);
    task->dest = cstr_dup(dest);
    task->flags = (isnan(mode) || isinf(mode)) ? 0 : (int)mode;
    task->next = g_tsc_fs_copy_file_libuv_async;
    g_tsc_fs_copy_file_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_copyfile(g_tsc_fs_uv_loop, &task->req, task->src, task->dest, task->flags, tsc_fs_copy_file_libuv_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_copy_file_libuv_finish(task, tsc_str_from_cstr("fs.copyFileSync: could not copy file"));
    }
    return promise;
}

typedef struct tsc_fs_cp_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* src;
    char* dest;
    bool recursive;
    bool force;
    bool error_on_exist;
    bool dereference;
    bool verbatim_symlinks;
    bool preserve_timestamps;
    int flags;
    double source_atime;
    double source_mtime;
    struct tsc_fs_cp_libuv_async* next;
} tsc_fs_cp_libuv_async_t;

static tsc_fs_cp_libuv_async_t* g_tsc_fs_cp_libuv_async = NULL;

static void tsc_fs_cp_libuv_remove(tsc_fs_cp_libuv_async_t* task) {
    tsc_fs_cp_libuv_async_t** cursor = &g_tsc_fs_cp_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_cp_libuv_finish(tsc_fs_cp_libuv_async_t* task, tsc_str_t* error) {
    if (error) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    free(task->src);
    free(task->dest);
    tsc_fs_cp_libuv_remove(task);
}

static void tsc_fs_cp_libuv_utime_cb(tsc_uv_fs_t* req);

static void tsc_fs_cp_libuv_start_utime(tsc_fs_cp_libuv_async_t* task) {
    int rc = uv_fs_utime(
        g_tsc_fs_uv_loop,
        &task->req,
        task->dest,
        task->source_atime,
        task->source_mtime,
        tsc_fs_cp_libuv_utime_cb
    );
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_libuv_finish(task, tsc_str_from_cstr("fs.cpSync: could not copy path"));
    }
}

static void tsc_fs_cp_libuv_copy_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_libuv_async_t* task = (tsc_fs_cp_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_cp_libuv_finish(task, tsc_str_from_cstr("fs.cpSync: could not copy path"));
        return;
    }
    if (task->preserve_timestamps) {
        tsc_fs_cp_libuv_start_utime(task);
    } else {
        tsc_fs_cp_libuv_finish(task, NULL);
    }
}

static void tsc_fs_cp_libuv_utime_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_libuv_async_t* task = (tsc_fs_cp_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    tsc_fs_cp_libuv_finish(task, result < 0
        ? tsc_str_from_cstr("fs.cpSync: could not copy path")
        : NULL);
}

static void tsc_fs_cp_libuv_start_copy(tsc_fs_cp_libuv_async_t* task) {
    int rc = uv_fs_copyfile(
        g_tsc_fs_uv_loop,
        &task->req,
        task->src,
        task->dest,
        task->flags,
        tsc_fs_cp_libuv_copy_cb
    );
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_libuv_finish(task, tsc_str_from_cstr("fs.cpSync: could not copy path"));
    }
}

static tsc_promise_t* tsc_fs_promises_cp_recursive_async(
    const tsc_str_t* src,
    const tsc_str_t* dest,
    bool force,
    bool error_on_exist,
    bool dereference,
    bool verbatim_symlinks,
    double mode,
    bool preserve_timestamps
);

static void tsc_fs_cp_libuv_dest_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_libuv_async_t* task = (tsc_fs_cp_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    bool exists = result >= 0;
    bool missing = result == -ENOENT || result == -ENOTDIR;
    uv_fs_req_cleanup(req);
    if (exists) {
        if ((task->flags & TSC_UV_FS_COPYFILE_EXCL) != 0 || (!task->force && task->error_on_exist)) {
            tsc_fs_cp_libuv_finish(task, tsc_str_from_cstr("fs.cpSync: could not copy path"));
        } else if (!task->force) {
            tsc_fs_cp_libuv_finish(task, NULL);
        } else {
            tsc_fs_cp_libuv_start_copy(task);
        }
        return;
    }
    if (!missing) {
        tsc_fs_cp_libuv_finish(task, tsc_str_from_cstr("fs.cpSync: could not copy path"));
        return;
    }
    tsc_fs_cp_libuv_start_copy(task);
}

static void tsc_fs_cp_libuv_stat_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_libuv_async_t* task = (tsc_fs_cp_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_cp_libuv_finish(task, tsc_str_from_cstr("fs.cpSync: could not copy path"));
        return;
    }

    tsc_uv_stat_t* statbuf = uv_fs_get_statbuf(req);
    bool regular = statbuf && S_ISREG((mode_t)statbuf->st_mode);
    if (regular && task->preserve_timestamps) {
        task->source_atime = (double)statbuf->st_atim.tv_sec + (double)statbuf->st_atim.tv_nsec / 1000000000.0;
        task->source_mtime = (double)statbuf->st_mtim.tv_sec + (double)statbuf->st_mtim.tv_nsec / 1000000000.0;
    }
    uv_fs_req_cleanup(req);
    if (!regular) {
        int fallback = fs_cp_recursive_cstr(
            task->src,
            task->dest,
            task->recursive,
            task->force,
            task->error_on_exist,
            task->dereference,
            task->verbatim_symlinks,
            task->flags,
            task->preserve_timestamps
        );
        tsc_fs_cp_libuv_finish(task, fallback == 0 ? NULL : tsc_str_from_cstr("fs.cpSync: could not copy path"));
        return;
    }

    if (!task->force || (task->flags & TSC_UV_FS_COPYFILE_EXCL) != 0) {
        int rc = uv_fs_lstat(g_tsc_fs_uv_loop, &task->req, task->dest, tsc_fs_cp_libuv_dest_cb);
        if (rc < 0) {
            uv_fs_req_cleanup(&task->req);
            tsc_fs_cp_libuv_finish(task, tsc_str_from_cstr("fs.cpSync: could not copy path"));
        }
        return;
    }
    tsc_fs_cp_libuv_start_copy(task);
}

tsc_promise_t* tsc_fs_promises_cp_async(
    const tsc_str_t* src,
    const tsc_str_t* dest,
    bool recursive,
    bool force,
    bool error_on_exist,
    bool dereference,
    bool verbatim_symlinks,
    double mode,
    bool preserve_timestamps
) {
    if (!tsc_os_text_valid(src)) return tsc_promise_reject(tsc_os_nul_error(src, "argument 'src'", TSC_OS_TEXT_PATH));
    if (!tsc_os_text_valid(dest)) return tsc_promise_reject(tsc_os_nul_error(dest, "argument 'dest'", TSC_OS_TEXT_PATH));
    if (recursive) {
        return tsc_fs_promises_cp_recursive_async(
            src,
            dest,
            force,
            error_on_exist,
            dereference,
            verbatim_symlinks,
            mode,
            preserve_timestamps
        );
    }
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_cp_libuv_async_t* task = (tsc_fs_cp_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_cp_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->src = cstr_dup(src);
    task->dest = cstr_dup(dest);
    task->recursive = recursive;
    task->force = force;
    task->error_on_exist = error_on_exist;
    task->dereference = dereference;
    task->verbatim_symlinks = verbatim_symlinks;
    task->preserve_timestamps = preserve_timestamps;
    task->flags = (isnan(mode) || isinf(mode)) ? 0 : (int)mode;
    task->next = g_tsc_fs_cp_libuv_async;
    g_tsc_fs_cp_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = dereference
        ? uv_fs_stat(g_tsc_fs_uv_loop, &task->req, task->src, tsc_fs_cp_libuv_stat_cb)
        : uv_fs_lstat(g_tsc_fs_uv_loop, &task->req, task->src, tsc_fs_cp_libuv_stat_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_libuv_finish(task, tsc_str_from_cstr("fs.cpSync: could not copy path"));
    }
    return promise;
}

typedef struct tsc_fs_cp_recursive_work {
    char* src;
    char* dest;
    struct tsc_fs_cp_recursive_work* next;
} tsc_fs_cp_recursive_work_t;

typedef struct tsc_fs_cp_recursive_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    bool force;
    bool error_on_exist;
    bool dereference;
    bool verbatim_symlinks;
    bool preserve_timestamps;
    int flags;
    tsc_fs_cp_recursive_work_t* work;
    char* current_src;
    char* current_dest;
    bool source_is_directory;
    bool source_is_symlink;
    int source_dir_mode;
    double source_atime;
    double source_mtime;
    char* link_target;
    struct tsc_fs_cp_recursive_libuv_async* next;
} tsc_fs_cp_recursive_libuv_async_t;

static tsc_fs_cp_recursive_libuv_async_t* g_tsc_fs_cp_recursive_libuv_async = NULL;

static void tsc_fs_cp_recursive_libuv_remove(tsc_fs_cp_recursive_libuv_async_t* task) {
    tsc_fs_cp_recursive_libuv_async_t** cursor = &g_tsc_fs_cp_recursive_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_cp_recursive_work_clear(tsc_fs_cp_recursive_libuv_async_t* task) {
    while (task->work) {
        tsc_fs_cp_recursive_work_t* item = task->work;
        task->work = item->next;
        free(item->src);
        free(item->dest);
        free(item);
    }
}

static void tsc_fs_cp_recursive_libuv_finish(tsc_fs_cp_recursive_libuv_async_t* task, tsc_str_t* error) {
    if (error) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    free(task->current_src);
    free(task->current_dest);
    free(task->link_target);
    tsc_fs_cp_recursive_work_clear(task);
    tsc_fs_cp_recursive_libuv_remove(task);
}

static bool tsc_fs_cp_recursive_push_owned(
    tsc_fs_cp_recursive_libuv_async_t* task,
    char* src,
    char* dest
) {
    tsc_fs_cp_recursive_work_t* item = (tsc_fs_cp_recursive_work_t*)malloc(sizeof(tsc_fs_cp_recursive_work_t));
    if (!item) return false;
    item->src = src;
    item->dest = dest;
    item->next = task->work;
    task->work = item;
    return true;
}

static void tsc_fs_cp_recursive_libuv_start_next(tsc_fs_cp_recursive_libuv_async_t* task);
static void tsc_fs_cp_recursive_libuv_start_source(tsc_fs_cp_recursive_libuv_async_t* task);
static void tsc_fs_cp_recursive_libuv_source_cb(tsc_uv_fs_t* req);
static void tsc_fs_cp_recursive_libuv_dest_cb(tsc_uv_fs_t* req);
static void tsc_fs_cp_recursive_libuv_scandir_cb(tsc_uv_fs_t* req);
static void tsc_fs_cp_recursive_libuv_mkdir_cb(tsc_uv_fs_t* req);
static void tsc_fs_cp_recursive_libuv_copy_cb(tsc_uv_fs_t* req);
static void tsc_fs_cp_recursive_libuv_utime_cb(tsc_uv_fs_t* req);
static void tsc_fs_cp_recursive_libuv_unlink_dest_cb(tsc_uv_fs_t* req);
static void tsc_fs_cp_recursive_libuv_link_target_cb(tsc_uv_fs_t* req);
static void tsc_fs_cp_recursive_libuv_symlink_cb(tsc_uv_fs_t* req);

static void tsc_fs_cp_recursive_libuv_release_current(tsc_fs_cp_recursive_libuv_async_t* task) {
    free(task->current_src);
    free(task->current_dest);
    free(task->link_target);
    task->current_src = NULL;
    task->current_dest = NULL;
    task->link_target = NULL;
    task->source_is_directory = false;
    task->source_is_symlink = false;
}

static void tsc_fs_cp_recursive_libuv_fail(tsc_fs_cp_recursive_libuv_async_t* task) {
    tsc_fs_cp_recursive_libuv_finish(task, tsc_str_from_cstr("fs.cpSync: could not copy path"));
}

static void tsc_fs_cp_recursive_libuv_start_source(tsc_fs_cp_recursive_libuv_async_t* task) {
    int rc = task->dereference
        ? uv_fs_stat(g_tsc_fs_uv_loop, &task->req, task->current_src, tsc_fs_cp_recursive_libuv_source_cb)
        : uv_fs_lstat(g_tsc_fs_uv_loop, &task->req, task->current_src, tsc_fs_cp_recursive_libuv_source_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_recursive_libuv_fail(task);
    }
}

static void tsc_fs_cp_recursive_libuv_start_dest_stat(tsc_fs_cp_recursive_libuv_async_t* task) {
    int rc = uv_fs_lstat(g_tsc_fs_uv_loop, &task->req, task->current_dest, tsc_fs_cp_recursive_libuv_dest_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_recursive_libuv_fail(task);
    }
}

static void tsc_fs_cp_recursive_libuv_start_scan(tsc_fs_cp_recursive_libuv_async_t* task) {
    int rc = uv_fs_scandir(g_tsc_fs_uv_loop, &task->req, task->current_src, 0, tsc_fs_cp_recursive_libuv_scandir_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_recursive_libuv_fail(task);
    }
}

static void tsc_fs_cp_recursive_libuv_start_mkdir(tsc_fs_cp_recursive_libuv_async_t* task) {
    int rc = uv_fs_mkdir(
        g_tsc_fs_uv_loop,
        &task->req,
        task->current_dest,
        task->source_dir_mode,
        tsc_fs_cp_recursive_libuv_mkdir_cb
    );
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_recursive_libuv_fail(task);
    }
}

static void tsc_fs_cp_recursive_libuv_start_copy(tsc_fs_cp_recursive_libuv_async_t* task) {
    int rc = uv_fs_copyfile(
        g_tsc_fs_uv_loop,
        &task->req,
        task->current_src,
        task->current_dest,
        task->flags,
        tsc_fs_cp_recursive_libuv_copy_cb
    );
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_recursive_libuv_fail(task);
    }
}

static void tsc_fs_cp_recursive_libuv_start_utime(tsc_fs_cp_recursive_libuv_async_t* task) {
    int rc = uv_fs_utime(
        g_tsc_fs_uv_loop,
        &task->req,
        task->current_dest,
        task->source_atime,
        task->source_mtime,
        tsc_fs_cp_recursive_libuv_utime_cb
    );
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_recursive_libuv_fail(task);
    }
}

static void tsc_fs_cp_recursive_libuv_start_unlink_dest(tsc_fs_cp_recursive_libuv_async_t* task) {
    int rc = uv_fs_unlink(g_tsc_fs_uv_loop, &task->req, task->current_dest, tsc_fs_cp_recursive_libuv_unlink_dest_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_recursive_libuv_fail(task);
    }
}

static void tsc_fs_cp_recursive_libuv_start_link_target(tsc_fs_cp_recursive_libuv_async_t* task) {
    int rc = task->verbatim_symlinks
        ? uv_fs_readlink(g_tsc_fs_uv_loop, &task->req, task->current_src, tsc_fs_cp_recursive_libuv_link_target_cb)
        : uv_fs_realpath(g_tsc_fs_uv_loop, &task->req, task->current_src, tsc_fs_cp_recursive_libuv_link_target_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_recursive_libuv_fail(task);
    }
}

static void tsc_fs_cp_recursive_libuv_start_symlink(tsc_fs_cp_recursive_libuv_async_t* task) {
    int rc = uv_fs_symlink(
        g_tsc_fs_uv_loop,
        &task->req,
        task->link_target,
        task->current_dest,
        0,
        tsc_fs_cp_recursive_libuv_symlink_cb
    );
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_cp_recursive_libuv_fail(task);
    }
}

static void tsc_fs_cp_recursive_libuv_source_done(tsc_fs_cp_recursive_libuv_async_t* task) {
    tsc_fs_cp_recursive_libuv_release_current(task);
    tsc_fs_cp_recursive_libuv_start_next(task);
}

static void tsc_fs_cp_recursive_libuv_start_next(tsc_fs_cp_recursive_libuv_async_t* task) {
    tsc_fs_cp_recursive_work_t* item;
    if (task->current_src != NULL) return;
    item = task->work;
    if (!item) {
        tsc_fs_cp_recursive_libuv_finish(task, NULL);
        return;
    }
    task->work = item->next;
    task->current_src = item->src;
    task->current_dest = item->dest;
    free(item);
    tsc_fs_cp_recursive_libuv_start_source(task);
}

static void tsc_fs_cp_recursive_libuv_source_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_cp_recursive_libuv_fail(task);
        return;
    }

    tsc_uv_stat_t* statbuf = uv_fs_get_statbuf(req);
    if (!statbuf) {
        uv_fs_req_cleanup(req);
        tsc_fs_cp_recursive_libuv_fail(task);
        return;
    }
    mode_t mode = (mode_t)statbuf->st_mode;
    task->source_is_directory = S_ISDIR(mode);
    task->source_is_symlink = !task->dereference && S_ISLNK(mode);
    bool source_is_regular = S_ISREG(mode);
    if (!task->source_is_directory && !task->source_is_symlink && !source_is_regular) {
        uv_fs_req_cleanup(req);
        tsc_fs_cp_recursive_libuv_fail(task);
        return;
    }
    task->source_dir_mode = (int)(mode & 0777);
    if (source_is_regular && task->preserve_timestamps) {
        task->source_atime = (double)statbuf->st_atim.tv_sec + (double)statbuf->st_atim.tv_nsec / 1000000000.0;
        task->source_mtime = (double)statbuf->st_mtim.tv_sec + (double)statbuf->st_mtim.tv_nsec / 1000000000.0;
    }
    uv_fs_req_cleanup(req);
    tsc_fs_cp_recursive_libuv_start_dest_stat(task);
}

static void tsc_fs_cp_recursive_libuv_dest_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    bool exists = result >= 0;
    bool missing = result == -ENOENT;
    bool dest_is_directory = false;
    if (exists) {
        tsc_uv_stat_t* statbuf = uv_fs_get_statbuf(req);
        dest_is_directory = statbuf && S_ISDIR((mode_t)statbuf->st_mode);
    }
    uv_fs_req_cleanup(req);
    if (!exists && !missing) {
        tsc_fs_cp_recursive_libuv_fail(task);
        return;
    }

    if (task->source_is_directory) {
        if (exists && !dest_is_directory) {
            tsc_fs_cp_recursive_libuv_fail(task);
        } else if (exists) {
            tsc_fs_cp_recursive_libuv_start_scan(task);
        } else {
            tsc_fs_cp_recursive_libuv_start_mkdir(task);
        }
        return;
    }

    if (task->source_is_symlink) {
        if (exists && !task->force && task->error_on_exist) {
            tsc_fs_cp_recursive_libuv_fail(task);
        } else if (exists && !task->force) {
            tsc_fs_cp_recursive_libuv_source_done(task);
        } else if (exists) {
            tsc_fs_cp_recursive_libuv_start_unlink_dest(task);
        } else {
            tsc_fs_cp_recursive_libuv_start_link_target(task);
        }
        return;
    }

    if (exists && ((task->flags & TSC_UV_FS_COPYFILE_EXCL) != 0 || (!task->force && task->error_on_exist))) {
        tsc_fs_cp_recursive_libuv_fail(task);
    } else if (exists && !task->force) {
        tsc_fs_cp_recursive_libuv_source_done(task);
    } else {
        tsc_fs_cp_recursive_libuv_start_copy(task);
    }
}

static void tsc_fs_cp_recursive_libuv_mkdir_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_cp_recursive_libuv_fail(task);
        return;
    }
    tsc_fs_cp_recursive_libuv_start_scan(task);
}

static void tsc_fs_cp_recursive_libuv_scandir_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_cp_recursive_libuv_fail(task);
        return;
    }
    tsc_uv_dirent_t ent;
    while (uv_fs_scandir_next(req, &ent) == 0) {
        if (!ent.name || strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) continue;
        char* child_src = fs_join_path_cstr(task->current_src, ent.name);
        char* child_dest = fs_join_path_cstr(task->current_dest, ent.name);
        if (!child_src || !child_dest || !tsc_fs_cp_recursive_push_owned(task, child_src, child_dest)) {
            free(child_src);
            free(child_dest);
            uv_fs_req_cleanup(req);
            tsc_fs_cp_recursive_libuv_fail(task);
            return;
        }
    }
    uv_fs_req_cleanup(req);
    tsc_fs_cp_recursive_libuv_source_done(task);
}

static void tsc_fs_cp_recursive_libuv_copy_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_cp_recursive_libuv_fail(task);
    } else if (task->preserve_timestamps) {
        tsc_fs_cp_recursive_libuv_start_utime(task);
    } else {
        tsc_fs_cp_recursive_libuv_source_done(task);
    }
}

static void tsc_fs_cp_recursive_libuv_utime_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_cp_recursive_libuv_fail(task);
    } else {
        tsc_fs_cp_recursive_libuv_source_done(task);
    }
}

static void tsc_fs_cp_recursive_libuv_unlink_dest_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_cp_recursive_libuv_fail(task);
    } else {
        tsc_fs_cp_recursive_libuv_start_link_target(task);
    }
}

static void tsc_fs_cp_recursive_libuv_link_target_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_cp_recursive_libuv_fail(task);
        return;
    }
    const char* target = task->verbatim_symlinks
        ? (const char*)uv_fs_get_ptr(req)
        : uv_fs_get_path(req);
    if (!target) {
        uv_fs_req_cleanup(req);
        tsc_fs_cp_recursive_libuv_fail(task);
        return;
    }
    size_t len = strlen(target);
    char* copy = (char*)malloc(len + 1);
    if (!copy) {
        uv_fs_req_cleanup(req);
        tsc_fs_cp_recursive_libuv_fail(task);
        return;
    }
    memcpy(copy, target, len + 1);
    uv_fs_req_cleanup(req);
    task->link_target = copy;
    tsc_fs_cp_recursive_libuv_start_symlink(task);
}

static void tsc_fs_cp_recursive_libuv_symlink_cb(tsc_uv_fs_t* req) {
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_cp_recursive_libuv_fail(task);
    } else {
        tsc_fs_cp_recursive_libuv_source_done(task);
    }
}

static tsc_promise_t* tsc_fs_promises_cp_recursive_async(
    const tsc_str_t* src,
    const tsc_str_t* dest,
    bool force,
    bool error_on_exist,
    bool dereference,
    bool verbatim_symlinks,
    double mode,
    bool preserve_timestamps
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_cp_recursive_libuv_async_t* task = (tsc_fs_cp_recursive_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_cp_recursive_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->force = force;
    task->error_on_exist = error_on_exist;
    task->dereference = dereference;
    task->verbatim_symlinks = verbatim_symlinks;
    task->preserve_timestamps = preserve_timestamps;
    task->flags = (isnan(mode) || isinf(mode)) ? 0 : (int)mode;
    task->next = g_tsc_fs_cp_recursive_libuv_async;
    g_tsc_fs_cp_recursive_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    char* root_src = cstr_dup(src);
    char* root_dest = cstr_dup(dest);
    if (!root_src || !root_dest || !tsc_fs_cp_recursive_push_owned(task, root_src, root_dest)) {
        free(root_src);
        free(root_dest);
        tsc_fs_cp_recursive_libuv_fail(task);
        return promise;
    }
    tsc_fs_cp_recursive_libuv_start_next(task);
    return promise;
}

typedef struct tsc_fs_rename_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* old_path;
    char* new_path;
    struct tsc_fs_rename_libuv_async* next;
} tsc_fs_rename_libuv_async_t;

static tsc_fs_rename_libuv_async_t* g_tsc_fs_rename_libuv_async = NULL;

static void tsc_fs_rename_libuv_remove(tsc_fs_rename_libuv_async_t* task) {
    tsc_fs_rename_libuv_async_t** cursor = &g_tsc_fs_rename_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_rename_libuv_finish(tsc_fs_rename_libuv_async_t* task, tsc_str_t* error) {
    if (error) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    free(task->old_path);
    free(task->new_path);
    tsc_fs_rename_libuv_remove(task);
}

static void tsc_fs_rename_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_rename_libuv_async_t* task = (tsc_fs_rename_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_rename_libuv_finish(task, tsc_str_from_cstr("fs.renameSync: could not rename path"));
        return;
    }
    tsc_fs_rename_libuv_finish(task, NULL);
}

tsc_promise_t* tsc_fs_promises_rename_async(const tsc_str_t* old_path, const tsc_str_t* new_path) {
    if (!tsc_os_text_valid(old_path)) return tsc_promise_reject(tsc_os_nul_error(old_path, "argument 'oldPath'", TSC_OS_TEXT_PATH));
    if (!tsc_os_text_valid(new_path)) return tsc_promise_reject(tsc_os_nul_error(new_path, "argument 'newPath'", TSC_OS_TEXT_PATH));
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_rename_libuv_async_t* task = (tsc_fs_rename_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_rename_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->old_path = cstr_dup(old_path);
    task->new_path = cstr_dup(new_path);
    task->next = g_tsc_fs_rename_libuv_async;
    g_tsc_fs_rename_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_rename(g_tsc_fs_uv_loop, &task->req, task->old_path, task->new_path, tsc_fs_rename_libuv_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_rename_libuv_finish(task, tsc_str_from_cstr("fs.renameSync: could not rename path"));
    }
    return promise;
}

typedef struct tsc_fs_link_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* old_path;
    char* new_path;
    bool symlink;
    struct tsc_fs_link_libuv_async* next;
} tsc_fs_link_libuv_async_t;

static tsc_fs_link_libuv_async_t* g_tsc_fs_link_libuv_async = NULL;

static void tsc_fs_link_libuv_remove(tsc_fs_link_libuv_async_t* task) {
    tsc_fs_link_libuv_async_t** cursor = &g_tsc_fs_link_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_link_libuv_finish(tsc_fs_link_libuv_async_t* task, tsc_str_t* error) {
    if (error) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    free(task->old_path);
    free(task->new_path);
    tsc_fs_link_libuv_remove(task);
}

static void tsc_fs_link_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_link_libuv_async_t* task = (tsc_fs_link_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_link_libuv_finish(task, tsc_str_from_cstr(task->symlink
            ? "fs.symlinkSync: could not create link"
            : "fs.linkSync: could not create link"));
        return;
    }
    tsc_fs_link_libuv_finish(task, NULL);
}

static tsc_promise_t* tsc_fs_promises_link_libuv_async(
    const tsc_str_t* old_path,
    const tsc_str_t* new_path,
    bool symlink
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_link_libuv_async_t* task = (tsc_fs_link_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_link_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->old_path = cstr_dup(old_path);
    task->new_path = cstr_dup(new_path);
    task->symlink = symlink;
    task->next = g_tsc_fs_link_libuv_async;
    g_tsc_fs_link_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = symlink
        ? uv_fs_symlink(g_tsc_fs_uv_loop, &task->req, task->old_path, task->new_path, 0, tsc_fs_link_libuv_cb)
        : uv_fs_link(g_tsc_fs_uv_loop, &task->req, task->old_path, task->new_path, tsc_fs_link_libuv_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_link_libuv_finish(task, tsc_str_from_cstr(symlink
            ? "fs.symlinkSync: could not create link"
            : "fs.linkSync: could not create link"));
    }
    return promise;
}

tsc_promise_t* tsc_fs_promises_symlink_async(const tsc_str_t* target, const tsc_str_t* path) {
    if (!tsc_os_text_valid(target)) return tsc_promise_reject(tsc_os_nul_error(target, "argument 'target'", TSC_OS_TEXT_PATH));
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_link_libuv_async(target, path, true);
}

tsc_promise_t* tsc_fs_promises_link_async(const tsc_str_t* existing_path, const tsc_str_t* new_path) {
    if (!tsc_os_text_valid(existing_path)) return tsc_promise_reject(tsc_os_nul_error(existing_path, "argument 'existingPath'", TSC_OS_TEXT_PATH));
    if (!tsc_os_text_valid(new_path)) return tsc_promise_reject(tsc_os_nul_error(new_path, "argument 'newPath'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_link_libuv_async(existing_path, new_path, false);
}

typedef struct tsc_fs_times_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    double atime;
    double mtime;
    bool lutimes;
    struct tsc_fs_times_libuv_async* next;
} tsc_fs_times_libuv_async_t;

static tsc_fs_times_libuv_async_t* g_tsc_fs_times_libuv_async = NULL;

static void tsc_fs_times_libuv_remove(tsc_fs_times_libuv_async_t* task) {
    tsc_fs_times_libuv_async_t** cursor = &g_tsc_fs_times_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_times_libuv_finish(tsc_fs_times_libuv_async_t* task, tsc_str_t* error) {
    if (error) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    free(task->path);
    tsc_fs_times_libuv_remove(task);
}

static void tsc_fs_times_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_times_libuv_async_t* task = (tsc_fs_times_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_times_libuv_finish(task, tsc_str_from_cstr(task->lutimes
            ? "fs.lutimesSync: could not update symlink timestamps"
            : "fs.utimesSync: could not update timestamps"));
        return;
    }
    tsc_fs_times_libuv_finish(task, NULL);
}

static tsc_promise_t* tsc_fs_promises_times_libuv_async(
    const tsc_str_t* path,
    double atime,
    double mtime,
    bool lutimes
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_times_libuv_async_t* task = (tsc_fs_times_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_times_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->atime = atime;
    task->mtime = mtime;
    task->lutimes = lutimes;
    task->next = g_tsc_fs_times_libuv_async;
    g_tsc_fs_times_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = lutimes
        ? uv_fs_lutime(g_tsc_fs_uv_loop, &task->req, task->path, task->atime, task->mtime, tsc_fs_times_libuv_cb)
        : uv_fs_utime(g_tsc_fs_uv_loop, &task->req, task->path, task->atime, task->mtime, tsc_fs_times_libuv_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_times_libuv_finish(task, tsc_str_from_cstr(lutimes
            ? "fs.lutimesSync: could not update symlink timestamps"
            : "fs.utimesSync: could not update timestamps"));
    }
    return promise;
}

tsc_promise_t* tsc_fs_promises_utimes_async(const tsc_str_t* path, double atime, double mtime) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_times_libuv_async(path, atime, mtime, false);
}

tsc_promise_t* tsc_fs_promises_lutimes_async(const tsc_str_t* path, double atime, double mtime) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_times_libuv_async(path, atime, mtime, true);
}

typedef struct tsc_fs_chmod_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    int mode;
    struct tsc_fs_chmod_libuv_async* next;
} tsc_fs_chmod_libuv_async_t;

static tsc_fs_chmod_libuv_async_t* g_tsc_fs_chmod_libuv_async = NULL;

static void tsc_fs_chmod_libuv_remove(tsc_fs_chmod_libuv_async_t* task) {
    tsc_fs_chmod_libuv_async_t** cursor = &g_tsc_fs_chmod_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_chmod_libuv_finish(tsc_fs_chmod_libuv_async_t* task, tsc_str_t* error) {
    if (error) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    free(task->path);
    tsc_fs_chmod_libuv_remove(task);
}

static void tsc_fs_chmod_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_chmod_libuv_async_t* task = (tsc_fs_chmod_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_chmod_libuv_finish(task, tsc_str_from_cstr("fs.chmodSync: could not change mode"));
        return;
    }
    tsc_fs_chmod_libuv_finish(task, NULL);
}

tsc_promise_t* tsc_fs_promises_chmod_async(const tsc_str_t* path, double mode) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_chmod_libuv_async_t* task = (tsc_fs_chmod_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_chmod_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->mode = (isnan(mode) || isinf(mode) || mode < 0) ? 0 : (int)mode;
    task->next = g_tsc_fs_chmod_libuv_async;
    g_tsc_fs_chmod_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_chmod(g_tsc_fs_uv_loop, &task->req, task->path, task->mode, tsc_fs_chmod_libuv_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_chmod_libuv_finish(task, tsc_str_from_cstr("fs.chmodSync: could not change mode"));
    }
    return promise;
}

typedef struct tsc_fs_chown_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    int uid;
    int gid;
    bool lchown;
    struct tsc_fs_chown_libuv_async* next;
} tsc_fs_chown_libuv_async_t;

static tsc_fs_chown_libuv_async_t* g_tsc_fs_chown_libuv_async = NULL;

static void tsc_fs_chown_libuv_remove(tsc_fs_chown_libuv_async_t* task) {
    tsc_fs_chown_libuv_async_t** cursor = &g_tsc_fs_chown_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_chown_libuv_finish(tsc_fs_chown_libuv_async_t* task, tsc_str_t* error) {
    if (error) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
    } else {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    }
    free(task->path);
    tsc_fs_chown_libuv_remove(task);
}

static void tsc_fs_chown_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_chown_libuv_async_t* task = (tsc_fs_chown_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        tsc_fs_chown_libuv_finish(task, tsc_str_from_cstr(task->lchown
            ? "fs.lchownSync: could not change ownership"
            : "fs.chownSync: could not change ownership"));
        return;
    }
    tsc_fs_chown_libuv_finish(task, NULL);
}

static tsc_promise_t* tsc_fs_promises_chown_libuv_async(
    const tsc_str_t* path,
    double uid,
    double gid,
    bool lchown
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_chown_libuv_async_t* task = (tsc_fs_chown_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_chown_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->uid = (isnan(uid) || isinf(uid)) ? 0 : (int)uid;
    task->gid = (isnan(gid) || isinf(gid)) ? 0 : (int)gid;
    task->lchown = lchown;
    task->next = g_tsc_fs_chown_libuv_async;
    g_tsc_fs_chown_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = lchown
        ? uv_fs_lchown(g_tsc_fs_uv_loop, &task->req, task->path, task->uid, task->gid, tsc_fs_chown_libuv_cb)
        : uv_fs_chown(g_tsc_fs_uv_loop, &task->req, task->path, task->uid, task->gid, tsc_fs_chown_libuv_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_chown_libuv_finish(task, tsc_str_from_cstr(lchown
            ? "fs.lchownSync: could not change ownership"
            : "fs.chownSync: could not change ownership"));
    }
    return promise;
}

tsc_promise_t* tsc_fs_promises_chown_async(const tsc_str_t* path, double uid, double gid) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_chown_libuv_async(path, uid, gid, false);
}

tsc_promise_t* tsc_fs_promises_lchown_async(const tsc_str_t* path, double uid, double gid) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_chown_libuv_async(path, uid, gid, true);
}

typedef struct tsc_fs_simple_mutation_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    int mode;
    int operation;
    bool force;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    bool done;
    struct tsc_fs_simple_mutation_libuv_async* next;
} tsc_fs_simple_mutation_libuv_async_t;

enum {
    TSC_FS_SIMPLE_MKDIR = 1,
    TSC_FS_SIMPLE_UNLINK = 2,
    TSC_FS_SIMPLE_RMDIR = 3,
    TSC_FS_SIMPLE_RM = 4,
};

static tsc_fs_simple_mutation_libuv_async_t* g_tsc_fs_simple_mutation_libuv_async = NULL;

static void tsc_fs_simple_mutation_libuv_remove(tsc_fs_simple_mutation_libuv_async_t* task) {
    tsc_fs_simple_mutation_libuv_async_t** cursor = &g_tsc_fs_simple_mutation_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_simple_mutation_libuv_finish(tsc_fs_simple_mutation_libuv_async_t* task, tsc_str_t* error) {
    if (task->done) return;
    task->done = true;
    if (!task->aborted) {
        if (error) {
            tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
        } else {
            tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
        }
    }
    free(task->path);
    tsc_fs_simple_mutation_libuv_remove(task);
}

static void tsc_fs_simple_mutation_libuv_abort(void* env) {
    tsc_fs_simple_mutation_libuv_async_t* task = (tsc_fs_simple_mutation_libuv_async_t*)env;
    if (!task || task->aborted || task->done) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    } else {
        tsc_fs_simple_mutation_libuv_finish(task, NULL);
    }
}

static const char* tsc_fs_simple_mutation_error(int operation) {
    return operation == TSC_FS_SIMPLE_MKDIR
        ? "fs.mkdirSync: could not create directory"
        : operation == TSC_FS_SIMPLE_UNLINK
            ? "fs.unlinkSync: could not remove file"
            : operation == TSC_FS_SIMPLE_RMDIR
                ? "fs.rmdirSync: could not remove directory"
                : "fs.rmSync: could not remove path";
}

static void tsc_fs_simple_mutation_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_simple_mutation_libuv_async_t* task = (tsc_fs_simple_mutation_libuv_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (task->aborted) {
        tsc_fs_simple_mutation_libuv_finish(task, NULL);
        return;
    }
    if (result < 0 && !(task->operation == TSC_FS_SIMPLE_RM && task->force && result == -ENOENT)) {
        tsc_fs_simple_mutation_libuv_finish(task, tsc_str_from_cstr(tsc_fs_simple_mutation_error(task->operation)));
        return;
    }
    tsc_fs_simple_mutation_libuv_finish(task, NULL);
}

static tsc_promise_t* tsc_fs_promises_simple_mutation_libuv_async(
    const tsc_str_t* path,
    double mode,
    int operation,
    bool force,
    tsc_value_t signal
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_simple_mutation_libuv_async_t* task = (tsc_fs_simple_mutation_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_simple_mutation_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->mode = (isnan(mode) || isinf(mode) || mode < 0) ? 0777 : (int)mode;
    task->operation = operation;
    task->force = force;
    task->signal = signal;
    task->next = g_tsc_fs_simple_mutation_libuv_async;
    g_tsc_fs_simple_mutation_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = operation == TSC_FS_SIMPLE_MKDIR
        ? uv_fs_mkdir(g_tsc_fs_uv_loop, &task->req, task->path, task->mode, tsc_fs_simple_mutation_libuv_cb)
        : operation == TSC_FS_SIMPLE_UNLINK
            ? uv_fs_unlink(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_simple_mutation_libuv_cb)
            : operation == TSC_FS_SIMPLE_RM
                ? uv_fs_unlink(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_simple_mutation_libuv_cb)
                : uv_fs_rmdir(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_simple_mutation_libuv_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_fs_simple_mutation_libuv_finish(task, tsc_str_from_cstr(tsc_fs_simple_mutation_error(operation)));
    } else {
        task->req_pending = true;
        tsc_abort_signal_add_callback(signal, tsc_fs_simple_mutation_libuv_abort, task);
    }
    return promise;
}

tsc_promise_t* tsc_fs_promises_mkdir_async(const tsc_str_t* path, double mode, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_simple_mutation_libuv_async(path, mode, TSC_FS_SIMPLE_MKDIR, false, signal);
}

typedef struct tsc_fs_mkdir_recursive_work {
    char* path;
    struct tsc_fs_mkdir_recursive_work* next;
} tsc_fs_mkdir_recursive_work_t;

typedef struct tsc_fs_mkdir_recursive_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    int mode;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    bool done;
    tsc_fs_mkdir_recursive_work_t* work;
    char* current_path;
    struct tsc_fs_mkdir_recursive_libuv_async* next;
} tsc_fs_mkdir_recursive_libuv_async_t;

static tsc_fs_mkdir_recursive_libuv_async_t* g_tsc_fs_mkdir_recursive_libuv_async = NULL;

static void tsc_fs_mkdir_recursive_libuv_remove(tsc_fs_mkdir_recursive_libuv_async_t* task) {
    tsc_fs_mkdir_recursive_libuv_async_t** cursor = &g_tsc_fs_mkdir_recursive_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_mkdir_recursive_work_clear(tsc_fs_mkdir_recursive_libuv_async_t* task) {
    while (task->work) {
        tsc_fs_mkdir_recursive_work_t* item = task->work;
        task->work = item->next;
        free(item->path);
        free(item);
    }
}

static void tsc_fs_mkdir_recursive_libuv_finish(tsc_fs_mkdir_recursive_libuv_async_t* task, bool success) {
    if (task->done) return;
    task->done = true;
    if (!task->aborted) {
        if (success) {
            tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
        } else {
            tsc_promise_reject_in_place(
                task->promise,
                tsc_value_string(tsc_str_from_cstr("fs.mkdirSync: could not create directory recursively"))
            );
        }
    }
    free(task->current_path);
    tsc_fs_mkdir_recursive_work_clear(task);
    tsc_fs_mkdir_recursive_libuv_remove(task);
}

static void tsc_fs_mkdir_recursive_libuv_abort(void* env) {
    tsc_fs_mkdir_recursive_libuv_async_t* task = (tsc_fs_mkdir_recursive_libuv_async_t*)env;
    if (!task || task->aborted || task->done) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    } else {
        tsc_fs_mkdir_recursive_libuv_finish(task, false);
    }
}

static bool tsc_fs_mkdir_recursive_push_owned(
    tsc_fs_mkdir_recursive_libuv_async_t* task,
    char* path
) {
    tsc_fs_mkdir_recursive_work_t* item = (tsc_fs_mkdir_recursive_work_t*)malloc(sizeof(tsc_fs_mkdir_recursive_work_t));
    if (!item) return false;
    item->path = path;
    item->next = task->work;
    task->work = item;
    return true;
}

static bool tsc_fs_mkdir_recursive_push_prefixes(
    tsc_fs_mkdir_recursive_libuv_async_t* task,
    const char* path
) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;
    if (len == 0) return false;

    /* Push longest prefixes first so the work stack processes parents first. */
    for (size_t end = len; end > 0; end--) {
        if (end != len && path[end - 1] != '/') continue;
        size_t prefix_len = end;
        while (prefix_len > 1 && path[prefix_len - 1] == '/') prefix_len--;
        char* prefix = (char*)malloc(prefix_len + 1);
        if (!prefix) return false;
        memcpy(prefix, path, prefix_len);
        prefix[prefix_len] = '\0';
        if (task->work && strcmp(task->work->path, prefix) == 0) {
            free(prefix);
            continue;
        }
        if (!tsc_fs_mkdir_recursive_push_owned(task, prefix)) {
            free(prefix);
            return false;
        }
    }
    return true;
}

static void tsc_fs_mkdir_recursive_libuv_start_next(tsc_fs_mkdir_recursive_libuv_async_t* task);

static void tsc_fs_mkdir_recursive_libuv_release_current(tsc_fs_mkdir_recursive_libuv_async_t* task) {
    free(task->current_path);
    task->current_path = NULL;
}

static void tsc_fs_mkdir_recursive_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_mkdir_recursive_libuv_async_t* task = (tsc_fs_mkdir_recursive_libuv_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (task->aborted) {
        tsc_fs_mkdir_recursive_libuv_finish(task, false);
        return;
    }
    if (result < 0 && result != -EEXIST) {
        tsc_fs_mkdir_recursive_libuv_finish(task, false);
        return;
    }
    tsc_fs_mkdir_recursive_libuv_release_current(task);
    tsc_fs_mkdir_recursive_libuv_start_next(task);
}

static void tsc_fs_mkdir_recursive_libuv_start_next(tsc_fs_mkdir_recursive_libuv_async_t* task) {
    tsc_fs_mkdir_recursive_work_t* item;
    if (task->aborted || task->done) return;
    if (task->current_path != NULL) return;
    item = task->work;
    if (!item) {
        tsc_fs_mkdir_recursive_libuv_finish(task, true);
        return;
    }
    task->work = item->next;
    task->current_path = item->path;
    free(item);
    int rc = uv_fs_mkdir(
        g_tsc_fs_uv_loop,
        &task->req,
        task->current_path,
        task->mode,
        tsc_fs_mkdir_recursive_libuv_cb
    );
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_fs_mkdir_recursive_libuv_finish(task, false);
    } else {
        task->req_pending = true;
    }
}

tsc_promise_t* tsc_fs_promises_mkdir_recursive_async(const tsc_str_t* path, double mode, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_mkdir_recursive_libuv_async_t* task = (tsc_fs_mkdir_recursive_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_mkdir_recursive_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->mode = (isnan(mode) || isinf(mode) || mode < 0) ? 0777 : (int)mode;
    task->signal = signal;
    task->next = g_tsc_fs_mkdir_recursive_libuv_async;
    g_tsc_fs_mkdir_recursive_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    char* root = cstr_dup(path);
    if (!root || !tsc_fs_mkdir_recursive_push_prefixes(task, root)) {
        free(root);
        tsc_fs_mkdir_recursive_libuv_finish(task, false);
        return promise;
    }
    free(root);
    tsc_abort_signal_add_callback(signal, tsc_fs_mkdir_recursive_libuv_abort, task);
    if (task->aborted) return promise;
    tsc_fs_mkdir_recursive_libuv_start_next(task);
    return promise;
}

tsc_promise_t* tsc_fs_promises_unlink_async(const tsc_str_t* path) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_simple_mutation_libuv_async(path, 0.0, TSC_FS_SIMPLE_UNLINK, false, tsc_value_undefined());
}

tsc_promise_t* tsc_fs_promises_rmdir_async(const tsc_str_t* path, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_simple_mutation_libuv_async(path, 0.0, TSC_FS_SIMPLE_RMDIR, false, signal);
}

tsc_promise_t* tsc_fs_promises_rm_async(const tsc_str_t* path, bool force, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_simple_mutation_libuv_async(path, 0.0, TSC_FS_SIMPLE_RM, force, signal);
}

typedef struct tsc_fs_rm_recursive_work {
    char* path;
    bool remove_dir;
    bool reject_non_dir;
    struct tsc_fs_rm_recursive_work* next;
} tsc_fs_rm_recursive_work_t;

typedef struct tsc_fs_rm_recursive_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    bool force;
    bool rmdir;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    bool done;
    tsc_fs_rm_recursive_work_t* work;
    char* current_path;
    bool current_reject_non_dir;
    struct tsc_fs_rm_recursive_libuv_async* next;
} tsc_fs_rm_recursive_libuv_async_t;

static tsc_fs_rm_recursive_libuv_async_t* g_tsc_fs_rm_recursive_libuv_async = NULL;

static void tsc_fs_rm_recursive_libuv_remove(tsc_fs_rm_recursive_libuv_async_t* task) {
    tsc_fs_rm_recursive_libuv_async_t** cursor = &g_tsc_fs_rm_recursive_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_rm_recursive_work_clear(tsc_fs_rm_recursive_libuv_async_t* task) {
    while (task->work) {
        tsc_fs_rm_recursive_work_t* item = task->work;
        task->work = item->next;
        free(item->path);
        free(item);
    }
}

static void tsc_fs_rm_recursive_libuv_finish(tsc_fs_rm_recursive_libuv_async_t* task, bool success) {
    if (task->done) return;
    task->done = true;
    if (!task->aborted) {
        if (success) {
            tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
        } else {
            const char* message = task->rmdir
                ? "fs.rmdirSync: could not remove directory"
                : "fs.rmSync: could not remove path";
            tsc_promise_reject_in_place(task->promise, tsc_value_string(tsc_str_from_cstr(message)));
        }
    }
    free(task->current_path);
    tsc_fs_rm_recursive_work_clear(task);
    tsc_fs_rm_recursive_libuv_remove(task);
}

static void tsc_fs_rm_recursive_libuv_abort(void* env) {
    tsc_fs_rm_recursive_libuv_async_t* task = (tsc_fs_rm_recursive_libuv_async_t*)env;
    if (!task || task->aborted || task->done) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    } else {
        tsc_fs_rm_recursive_libuv_finish(task, false);
    }
}

static bool tsc_fs_rm_recursive_push_owned(
    tsc_fs_rm_recursive_libuv_async_t* task,
    char* path,
    bool remove_dir,
    bool reject_non_dir
) {
    tsc_fs_rm_recursive_work_t* item = (tsc_fs_rm_recursive_work_t*)malloc(sizeof(tsc_fs_rm_recursive_work_t));
    if (!item) return false;
    item->path = path;
    item->remove_dir = remove_dir;
    item->reject_non_dir = reject_non_dir;
    item->next = task->work;
    task->work = item;
    return true;
}

static bool tsc_fs_rm_recursive_push(
    tsc_fs_rm_recursive_libuv_async_t* task,
    const char* path,
    bool remove_dir,
    bool reject_non_dir
) {
    size_t len = strlen(path);
    char* copy = (char*)malloc(len + 1);
    if (!copy) return false;
    memcpy(copy, path, len + 1);
    if (!tsc_fs_rm_recursive_push_owned(task, copy, remove_dir, reject_non_dir)) {
        free(copy);
        return false;
    }
    return true;
}

static void tsc_fs_rm_recursive_libuv_start_next(tsc_fs_rm_recursive_libuv_async_t* task);

static void tsc_fs_rm_recursive_libuv_release_current(tsc_fs_rm_recursive_libuv_async_t* task) {
    free(task->current_path);
    task->current_path = NULL;
}

static void tsc_fs_rm_recursive_libuv_unlink_cb(tsc_uv_fs_t* req) {
    tsc_fs_rm_recursive_libuv_async_t* task = (tsc_fs_rm_recursive_libuv_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (task->aborted) {
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return;
    }
    if (result < 0 && !(task->force && (result == -ENOENT || result == -ENOTDIR))) {
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return;
    }
    tsc_fs_rm_recursive_libuv_release_current(task);
    tsc_fs_rm_recursive_libuv_start_next(task);
}

static void tsc_fs_rm_recursive_libuv_rmdir_cb(tsc_uv_fs_t* req) {
    tsc_fs_rm_recursive_libuv_async_t* task = (tsc_fs_rm_recursive_libuv_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (task->aborted) {
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return;
    }
    if (result < 0 && !(task->force && (result == -ENOENT || result == -ENOTDIR))) {
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return;
    }
    tsc_fs_rm_recursive_libuv_release_current(task);
    tsc_fs_rm_recursive_libuv_start_next(task);
}

static void tsc_fs_rm_recursive_libuv_lstat_cb(tsc_uv_fs_t* req);
static void tsc_fs_rm_recursive_libuv_scandir_cb(tsc_uv_fs_t* req);

static void tsc_fs_rm_recursive_libuv_start_current(tsc_fs_rm_recursive_libuv_async_t* task) {
    int rc;
    if (task->aborted || task->done) return;
    if (task->current_path == NULL) {
        tsc_fs_rm_recursive_libuv_start_next(task);
        return;
    }
    rc = uv_fs_lstat(
        g_tsc_fs_uv_loop,
        &task->req,
        task->current_path,
        tsc_fs_rm_recursive_libuv_lstat_cb
    );
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_fs_rm_recursive_libuv_finish(task, false);
    } else {
        task->req_pending = true;
    }
}

static void tsc_fs_rm_recursive_libuv_start_next(tsc_fs_rm_recursive_libuv_async_t* task) {
    tsc_fs_rm_recursive_work_t* item;
    if (task->aborted || task->done) return;
    if (task->current_path != NULL) return;
    item = task->work;
    if (!item) {
        tsc_fs_rm_recursive_libuv_finish(task, true);
        return;
    }
    task->work = item->next;
    task->current_path = item->path;
    task->current_reject_non_dir = item->reject_non_dir;
    bool remove_dir = item->remove_dir;
    free(item);
    if (remove_dir) {
        int rc = uv_fs_rmdir(g_tsc_fs_uv_loop, &task->req, task->current_path, tsc_fs_rm_recursive_libuv_rmdir_cb);
        if (rc < 0) {
            task->req_pending = false;
            uv_fs_req_cleanup(&task->req);
            tsc_fs_rm_recursive_libuv_finish(task, false);
        } else {
            task->req_pending = true;
        }
    } else {
        tsc_fs_rm_recursive_libuv_start_current(task);
    }
}

static void tsc_fs_rm_recursive_libuv_scandir_cb(tsc_uv_fs_t* req) {
    tsc_fs_rm_recursive_libuv_async_t* task = (tsc_fs_rm_recursive_libuv_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    if (task->aborted) {
        uv_fs_req_cleanup(req);
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return;
    }
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return;
    }

    if (!tsc_fs_rm_recursive_push(task, task->current_path, true, false)) {
        uv_fs_req_cleanup(req);
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return;
    }
    tsc_uv_dirent_t ent;
    while (uv_fs_scandir_next(req, &ent) == 0) {
        if (!ent.name || strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) continue;
        char* child = fs_join_path_cstr(task->current_path, ent.name);
        if (!child || !tsc_fs_rm_recursive_push_owned(task, child, false, false)) {
            free(child);
            uv_fs_req_cleanup(req);
            tsc_fs_rm_recursive_libuv_finish(task, false);
            return;
        }
    }
    uv_fs_req_cleanup(req);
    tsc_fs_rm_recursive_libuv_release_current(task);
    tsc_fs_rm_recursive_libuv_start_next(task);
}

static void tsc_fs_rm_recursive_libuv_lstat_cb(tsc_uv_fs_t* req) {
    tsc_fs_rm_recursive_libuv_async_t* task = (tsc_fs_rm_recursive_libuv_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    if (task->aborted) {
        uv_fs_req_cleanup(req);
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return;
    }
    if (result < 0) {
        uv_fs_req_cleanup(req);
        if (task->force && (result == -ENOENT || result == -ENOTDIR)) {
            tsc_fs_rm_recursive_libuv_release_current(task);
            tsc_fs_rm_recursive_libuv_start_next(task);
        } else {
            tsc_fs_rm_recursive_libuv_finish(task, false);
        }
        return;
    }

    tsc_uv_stat_t* statbuf = uv_fs_get_statbuf(req);
    bool is_directory = statbuf && S_ISDIR((mode_t)statbuf->st_mode);
    uv_fs_req_cleanup(req);
    if (!is_directory && task->current_reject_non_dir) {
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return;
    }
    if (is_directory) {
        int rc = uv_fs_scandir(g_tsc_fs_uv_loop, &task->req, task->current_path, 0, tsc_fs_rm_recursive_libuv_scandir_cb);
        if (rc < 0) {
            uv_fs_req_cleanup(&task->req);
            tsc_fs_rm_recursive_libuv_finish(task, false);
        }
        return;
    }

    int rc = uv_fs_unlink(g_tsc_fs_uv_loop, &task->req, task->current_path, tsc_fs_rm_recursive_libuv_unlink_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_rm_recursive_libuv_finish(task, false);
    }
}

static tsc_promise_t* tsc_fs_promises_recursive_remove_async(const tsc_str_t* path, bool force, bool rmdir, tsc_value_t signal) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_rm_recursive_libuv_async_t* task = (tsc_fs_rm_recursive_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_rm_recursive_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->force = force;
    task->rmdir = rmdir;
    task->signal = signal;
    task->next = g_tsc_fs_rm_recursive_libuv_async;
    g_tsc_fs_rm_recursive_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    char* root = cstr_dup(path);
    if (!root || !tsc_fs_rm_recursive_push_owned(task, root, false, rmdir)) {
        free(root);
        tsc_fs_rm_recursive_libuv_finish(task, false);
        return promise;
    }
    tsc_abort_signal_add_callback(signal, tsc_fs_rm_recursive_libuv_abort, task);
    if (task->aborted) return promise;
    tsc_fs_rm_recursive_libuv_start_next(task);
    return promise;
}

tsc_promise_t* tsc_fs_promises_rm_recursive_async(const tsc_str_t* path, bool force, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_recursive_remove_async(path, force, false, signal);
}

tsc_promise_t* tsc_fs_promises_rmdir_recursive_async(const tsc_str_t* path, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_recursive_remove_async(path, false, true, signal);
}

typedef struct tsc_fs_truncate_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    int fd;
    int64_t length;
    tsc_str_t* error;
    struct tsc_fs_truncate_libuv_async* next;
} tsc_fs_truncate_libuv_async_t;

static tsc_fs_truncate_libuv_async_t* g_tsc_fs_truncate_libuv_async = NULL;

static void tsc_fs_truncate_libuv_remove(tsc_fs_truncate_libuv_async_t* task) {
    tsc_fs_truncate_libuv_async_t** cursor = &g_tsc_fs_truncate_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_truncate_libuv_finish(tsc_fs_truncate_libuv_async_t* task, bool success) {
    if (success) {
        tsc_promise_fulfill_in_place(task->promise, tsc_value_undefined());
    } else {
        tsc_promise_reject_in_place(
            task->promise,
            tsc_value_string(task->error ? task->error : tsc_str_from_cstr("fs.truncateSync: could not truncate path"))
        );
    }
    free(task->path);
    tsc_fs_truncate_libuv_remove(task);
}

static void tsc_fs_truncate_libuv_close_cb(tsc_uv_fs_t* req);

static void tsc_fs_truncate_libuv_close_or_finish(tsc_fs_truncate_libuv_async_t* task, bool success) {
    int rc = uv_fs_close(g_tsc_fs_uv_loop, &task->req, task->fd, tsc_fs_truncate_libuv_close_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        if (success) task->error = tsc_str_from_cstr("fs.truncateSync: could not truncate path");
        tsc_fs_truncate_libuv_finish(task, false);
    }
}

static void tsc_fs_truncate_libuv_close_cb(tsc_uv_fs_t* req) {
    tsc_fs_truncate_libuv_async_t* task = (tsc_fs_truncate_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.truncateSync: could not truncate path");
        tsc_fs_truncate_libuv_finish(task, false);
        return;
    }
    tsc_fs_truncate_libuv_finish(task, task->error == NULL);
}

static void tsc_fs_truncate_libuv_ftruncate_cb(tsc_uv_fs_t* req) {
    tsc_fs_truncate_libuv_async_t* task = (tsc_fs_truncate_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.truncateSync: could not truncate path");
        tsc_fs_truncate_libuv_close_or_finish(task, false);
        return;
    }
    tsc_fs_truncate_libuv_close_or_finish(task, true);
}

static void tsc_fs_truncate_libuv_open_cb(tsc_uv_fs_t* req) {
    tsc_fs_truncate_libuv_async_t* task = (tsc_fs_truncate_libuv_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    if (result < 0) {
        task->error = tsc_str_from_cstr("fs.truncateSync: could not truncate path");
        tsc_fs_truncate_libuv_finish(task, false);
        return;
    }
    task->fd = (int)result;
    int rc = uv_fs_ftruncate(g_tsc_fs_uv_loop, &task->req, task->fd, task->length, tsc_fs_truncate_libuv_ftruncate_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr("fs.truncateSync: could not truncate path");
        tsc_fs_truncate_libuv_close_or_finish(task, false);
    }
}

tsc_promise_t* tsc_fs_promises_truncate_async(const tsc_str_t* path, double len) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_truncate_libuv_async_t* task = (tsc_fs_truncate_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_truncate_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->fd = -1;
    task->length = (len < 0.0 || isnan(len) || isinf(len)) ? 0 : (int64_t)len;
    task->next = g_tsc_fs_truncate_libuv_async;
    g_tsc_fs_truncate_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_open(g_tsc_fs_uv_loop, &task->req, task->path, O_WRONLY, 0, tsc_fs_truncate_libuv_open_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        task->error = tsc_str_from_cstr("fs.truncateSync: could not truncate path");
        tsc_fs_truncate_libuv_finish(task, false);
    }
    return promise;
}

typedef struct tsc_fs_realpath_libuv_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    char* path;
    int encoding;
    bool readlink;
    bool mkdtemp;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    struct tsc_fs_realpath_libuv_async* next;
} tsc_fs_realpath_libuv_async_t;

static tsc_fs_realpath_libuv_async_t* g_tsc_fs_realpath_libuv_async = NULL;

static void tsc_fs_realpath_libuv_remove(tsc_fs_realpath_libuv_async_t* task) {
    tsc_fs_realpath_libuv_async_t** cursor = &g_tsc_fs_realpath_libuv_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_realpath_libuv_finish(
    tsc_fs_realpath_libuv_async_t* task,
    tsc_value_t value,
    void* ptr_value,
    tsc_str_t* error
) {
    if (!task->aborted) {
        if (error) {
            tsc_promise_reject_in_place(task->promise, tsc_value_string(error));
        } else if (ptr_value) {
            tsc_promise_fulfill_in_place(task->promise, tsc_value_buffer(ptr_value));
        } else {
            tsc_promise_fulfill_in_place(task->promise, value);
        }
    }
    free(task->path);
    tsc_fs_realpath_libuv_remove(task);
}

static void tsc_fs_realpath_libuv_abort(void* env) {
    tsc_fs_realpath_libuv_async_t* task = (tsc_fs_realpath_libuv_async_t*)env;
    if (!task || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) {
        (void)uv_cancel((void*)&task->req);
    }
}

static void tsc_fs_realpath_libuv_cb(tsc_uv_fs_t* req) {
    tsc_fs_realpath_libuv_async_t* task = (tsc_fs_realpath_libuv_async_t*)req;
    task->req_pending = false;
    ssize_t result = uv_fs_get_result(req);
    if (task->aborted) {
        uv_fs_req_cleanup(req);
        tsc_fs_realpath_libuv_finish(task, tsc_value_undefined(), NULL, NULL);
        return;
    }
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_realpath_libuv_finish(
            task,
            tsc_value_undefined(),
            NULL,
            tsc_str_from_cstr(task->mkdtemp
                ? "fs.mkdtempSync: could not create directory"
                : task->readlink
                    ? "fs.readlinkSync: could not read link"
                    : "fs.realpathSync: could not resolve path")
        );
        return;
    }

    const char* resolved = task->mkdtemp
        ? uv_fs_get_path(req)
        : (const char*)uv_fs_get_ptr(req);
    if (!resolved) {
        uv_fs_req_cleanup(req);
        tsc_fs_realpath_libuv_finish(
            task,
            tsc_value_undefined(),
            NULL,
            tsc_str_from_cstr(task->mkdtemp
                ? "fs.mkdtempSync: could not create directory"
                : task->readlink
                    ? "fs.readlinkSync: could not read link"
                    : "fs.realpathSync: could not resolve path")
        );
        return;
    }

    tsc_str_t* path = tsc_str_from_cstr(resolved);
    tsc_value_t value = tsc_value_undefined();
    void* ptr_value = NULL;
    if (task->encoding == 3) {
        ptr_value = tsc_buffer_from_str(path, NULL);
    } else if (task->encoding == 1 || task->encoding == 2) {
        tsc_buffer_t* bytes = tsc_buffer_from_str(path, NULL);
        value = tsc_value_string(tsc_buffer_to_string(bytes, task->encoding == 1
            ? tsc_str_from_lit("hex", 3)
            : tsc_str_from_lit("base64", 6)));
    } else {
        value = tsc_value_string(path);
    }
    uv_fs_req_cleanup(req);
    tsc_fs_realpath_libuv_finish(task, value, ptr_value, NULL);
}

static tsc_promise_t* tsc_fs_promises_path_result_async(
    const tsc_str_t* path,
    int encoding,
    bool readlink,
    bool mkdtemp,
    tsc_value_t signal
) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_realpath_libuv_async_t* task = (tsc_fs_realpath_libuv_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_realpath_libuv_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->encoding = encoding;
    task->readlink = readlink;
    task->mkdtemp = mkdtemp;
    task->signal = signal;
    if (mkdtemp) {
        size_t prefix_len = strlen(task->path);
        char* template = (char*)malloc(prefix_len + 7);
        memcpy(template, task->path, prefix_len);
        memcpy(template + prefix_len, "XXXXXX", 7);
        free(task->path);
        task->path = template;
    }
    task->next = g_tsc_fs_realpath_libuv_async;
    g_tsc_fs_realpath_libuv_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = readlink
        ? uv_fs_readlink(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_realpath_libuv_cb)
        : mkdtemp
            ? uv_fs_mkdtemp(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_realpath_libuv_cb)
            : uv_fs_realpath(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_realpath_libuv_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_fs_realpath_libuv_finish(
            task,
            tsc_value_undefined(),
            NULL,
            tsc_str_from_cstr(mkdtemp
                ? "fs.mkdtempSync: could not create directory"
                : readlink
                    ? "fs.readlinkSync: could not read link"
                    : "fs.realpathSync: could not resolve path")
        );
    } else {
        task->req_pending = true;
        tsc_abort_signal_add_callback(signal, tsc_fs_realpath_libuv_abort, task);
    }
    return promise;
}

tsc_promise_t* tsc_fs_promises_realpath_async(const tsc_str_t* path, int encoding, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_path_result_async(path, encoding, false, false, signal);
}

tsc_promise_t* tsc_fs_promises_readlink_async(const tsc_str_t* path, int encoding, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_path_result_async(path, encoding, true, false, signal);
}

tsc_promise_t* tsc_fs_promises_mkdtemp_async(const tsc_str_t* prefix, int encoding, tsc_value_t signal) {
    if (!tsc_os_text_valid(prefix)) return tsc_promise_reject(tsc_os_nul_error(prefix, "argument 'prefix'", TSC_OS_TEXT_PATH));
    return tsc_fs_promises_path_result_async(prefix, encoding, false, true, signal);
}

#ifdef TSC_HAS_LIBUV
static bool tsc_fs_dir_libuv_pending(void);
#endif

bool tsc_fs_libuv_pending(void) {
    return g_tsc_fs_open_async != NULL || g_tsc_fs_file_handle_close_async != NULL || g_tsc_fs_file_handle_io_async != NULL || g_tsc_fs_file_handle_vector_io_async != NULL || g_tsc_fs_file_handle_stat_async != NULL || g_tsc_fs_file_handle_truncate_async != NULL || g_tsc_fs_file_handle_sync_async != NULL || g_tsc_fs_file_handle_metadata_async != NULL || g_tsc_fs_file_handle_append_async != NULL || g_tsc_fs_read_file_async != NULL || g_tsc_fs_write_file_async != NULL || g_tsc_fs_readdir_async != NULL || g_tsc_fs_readdir_recursive_async != NULL || g_tsc_fs_access_async != NULL || g_tsc_fs_stats_libuv_async != NULL || g_tsc_fs_statfs_libuv_async != NULL || g_tsc_fs_copy_file_libuv_async != NULL || g_tsc_fs_cp_libuv_async != NULL || g_tsc_fs_cp_recursive_libuv_async != NULL || g_tsc_fs_rename_libuv_async != NULL || g_tsc_fs_link_libuv_async != NULL || g_tsc_fs_times_libuv_async != NULL || g_tsc_fs_chmod_libuv_async != NULL || g_tsc_fs_chown_libuv_async != NULL || g_tsc_fs_simple_mutation_libuv_async != NULL || g_tsc_fs_mkdir_recursive_libuv_async != NULL || g_tsc_fs_rm_recursive_libuv_async != NULL || g_tsc_fs_truncate_libuv_async != NULL || g_tsc_fs_realpath_libuv_async != NULL || tsc_fs_dir_libuv_pending();
}

void tsc_fs_libuv_run_once(bool block) {
    if (!tsc_fs_libuv_pending()) return;
    (void)uv_run(g_tsc_fs_uv_loop, block ? TSC_UV_RUN_ONCE : TSC_UV_RUN_NOWAIT);
}
#else
bool tsc_fs_libuv_pending(void) { return false; }
void tsc_fs_libuv_run_once(bool block) { (void)block; }
/* A program that imports fs or fs/promises compiles with TSC_HAS_LIBUV
 * (and is rejected when libuv is missing), so without it these entry
 * points are unreachable. tsc_fs_owner.c still references them, and a
 * link without LTO, which keeps the unreferenced callers, needs their
 * symbols: each one fails closed. */
#define TSC_FS_NO_LIBUV "filesystem operation requires libuv"
int tsc_fs_open_flags_value(tsc_value_t value) { (void)value;tsc_throw_error(TSC_ERROR_TYPE,tsc_str_from_cstr(TSC_FS_NO_LIBUV));return 0; }
tsc_promise_t* tsc_fs_promises_access_async(const tsc_str_t* path, double mode, tsc_value_t signal) { (void)path;(void)mode;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_chmod_async(const tsc_str_t* path, double mode) { (void)path;(void)mode;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_chown_async(const tsc_str_t* path, double uid, double gid) { (void)path;(void)uid;(void)gid;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_copy_file_async(const tsc_str_t* src, const tsc_str_t* dest, double mode) { (void)src;(void)dest;(void)mode;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_cp_async(const tsc_str_t* src, const tsc_str_t* dest, bool recursive, bool force, bool error_on_exist, bool dereference, bool verbatim_symlinks, double mode, bool preserve_timestamps) { (void)src;(void)dest;(void)recursive;(void)force;(void)error_on_exist;(void)dereference;(void)verbatim_symlinks;(void)mode;(void)preserve_timestamps;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_fchmod_async(double fd, double mode) { (void)fd;(void)mode;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_fchown_async(double fd, double uid, double gid) { (void)fd;(void)uid;(void)gid;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_fdatasync_async(double fd) { (void)fd;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_fstat_async(double fd) { (void)fd;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_fsync_async(double fd) { (void)fd;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_ftruncate_async(double fd, double length) { (void)fd;(void)length;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_futimes_async(double fd, double atime, double mtime) { (void)fd;(void)atime;(void)mtime;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_lchown_async(const tsc_str_t* path, double uid, double gid) { (void)path;(void)uid;(void)gid;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_link_async(const tsc_str_t* existing_path, const tsc_str_t* new_path) { (void)existing_path;(void)new_path;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_lutimes_async(const tsc_str_t* path, double atime, double mtime) { (void)path;(void)atime;(void)mtime;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_mkdir_async(const tsc_str_t* path, double mode, tsc_value_t signal) { (void)path;(void)mode;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_mkdir_recursive_async(const tsc_str_t* path, double mode, tsc_value_t signal) { (void)path;(void)mode;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_mkdtemp_async(const tsc_str_t* prefix, int encoding, tsc_value_t signal) { (void)prefix;(void)encoding;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_open_async(const tsc_str_t* path, const tsc_str_t* flags_str, double flags_num, bool flags_is_num, double mode) { (void)path;(void)flags_str;(void)flags_num;(void)flags_is_num;(void)mode;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_readdir_async(const tsc_str_t* path, bool want_buffer, tsc_value_t signal) { (void)path;(void)want_buffer;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_readdir_dirents_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) { (void)path;(void)encoding;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_readdir_encoded_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) { (void)path;(void)encoding;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_readdir_recursive_async(const tsc_str_t* path, bool want_buffer, tsc_value_t signal) { (void)path;(void)want_buffer;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_readdir_recursive_dirents_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) { (void)path;(void)encoding;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_readdir_recursive_encoded_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) { (void)path;(void)encoding;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_read_file_async(const tsc_str_t* path, bool want_buffer, tsc_value_t signal) { (void)path;(void)want_buffer;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_read_file_encoded_async(const tsc_str_t* path, tsc_str_t* encoding, tsc_value_t signal) { (void)path;(void)encoding;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_readlink_async(const tsc_str_t* path, int encoding, tsc_value_t signal) { (void)path;(void)encoding;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_realpath_async(const tsc_str_t* path, int encoding, tsc_value_t signal) { (void)path;(void)encoding;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_rename_async(const tsc_str_t* old_path, const tsc_str_t* new_path) { (void)old_path;(void)new_path;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_rm_async(const tsc_str_t* path, bool force, tsc_value_t signal) { (void)path;(void)force;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_rmdir_async(const tsc_str_t* path, tsc_value_t signal) { (void)path;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_rmdir_recursive_async(const tsc_str_t* path, tsc_value_t signal) { (void)path;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_rm_recursive_async(const tsc_str_t* path, bool force, tsc_value_t signal) { (void)path;(void)force;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_statfs_async(const tsc_str_t* path, tsc_value_t signal) { (void)path;(void)signal;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_symlink_async(const tsc_str_t* target, const tsc_str_t* path) { (void)target;(void)path;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_truncate_async(const tsc_str_t* path, double len) { (void)path;(void)len;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_unlink_async(const tsc_str_t* path) { (void)path;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_utimes_async(const tsc_str_t* path, double atime, double mtime) { (void)path;(void)atime;(void)mtime;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
tsc_promise_t* tsc_fs_promises_write_file_buffer_flags_async(const tsc_str_t* path,const tsc_buffer_t* data,int flags,double mode,bool flush,tsc_value_t signal,tsc_value_t opened_options) { (void)path;(void)data;(void)flags;(void)mode;(void)flush;(void)signal;(void)opened_options;return tsc_promise_reject(tsc_value_string(tsc_str_from_cstr(TSC_FS_NO_LIBUV))); }
#endif

struct tsc_fs_stats {
    tsc_object_t* object;
    double dev;
    double ino;
    double size;
    double mode;
    double nlink;
    double uid;
    double gid;
    double rdev;
    double blksize;
    double blocks;
    double atime_ms;
    double mtime_ms;
    double ctime_ms;
    double birthtime_ms;
    bool is_file;
    bool is_directory;
    bool is_symbolic_link;
    bool is_block_device;
    bool is_character_device;
    bool is_fifo;
    bool is_socket;
};



void fs_kind_from_mode(mode_t mode, bool* is_file, bool* is_directory, bool* is_symbolic_link, bool* is_block_device, bool* is_character_device, bool* is_fifo, bool* is_socket) {
    *is_file = S_ISREG(mode);
    *is_directory = S_ISDIR(mode);
    *is_symbolic_link = S_ISLNK(mode);
    *is_block_device = S_ISBLK(mode);
    *is_character_device = S_ISCHR(mode);
    *is_fifo = S_ISFIFO(mode);
    *is_socket = S_ISSOCK(mode);
}

/* Native filesystem results publish their declared members when a tagged
 * Reference crosses the URL path boundary. The descriptor collection is also
 * the single source of member identity and field projection. */
typedef struct { const char* name; size_t offset; mode_t kind; bool date; } fs_stats_member_t;
#define STATS_FIELD(name, field) {name, offsetof(tsc_fs_stats_t, field), 0, false}
static const fs_stats_member_t fs_stats_members[] = {
    STATS_FIELD("dev",dev), STATS_FIELD("mode",mode), STATS_FIELD("nlink",nlink),
    STATS_FIELD("uid",uid), STATS_FIELD("gid",gid), STATS_FIELD("rdev",rdev),
    STATS_FIELD("blksize",blksize), STATS_FIELD("ino",ino), STATS_FIELD("size",size),
    STATS_FIELD("blocks",blocks), STATS_FIELD("atimeMs",atime_ms),
    STATS_FIELD("mtimeMs",mtime_ms), STATS_FIELD("ctimeMs",ctime_ms), STATS_FIELD("birthtimeMs",birthtime_ms),
    {"isDirectory",0,S_IFDIR,false},{"isFile",0,S_IFREG,false},
    {"isBlockDevice",0,S_IFBLK,false},{"isCharacterDevice",0,S_IFCHR,false},
    {"isSymbolicLink",0,S_IFLNK,false},{"isFIFO",0,S_IFIFO,false},{"isSocket",0,S_IFSOCK,false},
    {"atime",0,0,true},{"mtime",0,0,true},{"ctime",0,0,true},{"birthtime",0,0,true},
};
#undef STATS_FIELD
typedef struct { tsc_value_t prototype; void* prototype_root; } fs_stats_realm_t;
static const char fs_stats_realm_key;
static tsc_value_t fs_stats_check_mode(void* env,tsc_value_t receiver,tsc_array_t* args) {
    (void)env;
    tsc_value_t mode=tsc_value_bit_and(tsc_value_get_prop(receiver,tsc_str_from_lit("mode",4)),tsc_value_num(S_IFMT));
    tsc_value_t kind=args&&args->len?TSC_ARR(tsc_value_t,args,0):tsc_value_undefined();
    return tsc_value_bool(tsc_value_eq(mode,kind));
}
static void fs_stats_publish_date(tsc_value_t receiver, tsc_str_t* name, tsc_value_t value) {
    if (!tsc_value_is_object(receiver) ||
        !tsc_value_define_property_desc(receiver,name,value,true,true,true,true,true,true,true))
        tsc_throw_error(TSC_ERROR_TYPE,tsc_str_from_cstr("Stats date publication requires a writable object"));
}
static tsc_value_t fs_stats_date_set(void* env,tsc_value_t receiver,tsc_array_t* args) {
    const fs_stats_member_t* member=env;
    tsc_value_t value=args&&args->len?TSC_ARR(tsc_value_t,args,0):tsc_value_undefined();
    fs_stats_publish_date(receiver,tsc_str_from_cstr(member->name),value);
    return tsc_value_undefined();
}
static tsc_value_t fs_stats_member_apply(void* env,tsc_value_t receiver,tsc_array_t* args) {
    (void)args;const fs_stats_member_t* member=env;
    if(member->date) {
        void* volatile receiver_root=tsc_value_gc_root(receiver);
        tsc_str_t* name=tsc_str_from_cstr(member->name);
        tsc_str_t* milliseconds=tsc_str_concat(name,tsc_str_from_lit("Ms",2));
        tsc_value_t value=tsc_value_date(tsc_date_from_value(tsc_value_get_prop(receiver,milliseconds)));
        void* volatile value_root=tsc_value_gc_root(value);
        fs_stats_publish_date(receiver,name,value);
        (void)receiver_root;(void)value_root;
        return value;
    }
    tsc_value_t method=tsc_value_get_prop(receiver,tsc_str_from_lit("_checkModeProperty",18));
    tsc_value_t kind=tsc_value_num(member->kind);
    return tsc_value_apply_function(method,receiver,tsc_value_array(tsc_array_from_buf(sizeof(tsc_value_t),&kind,1)));
}
tsc_value_t tsc_value_fs_stats(tsc_fs_stats_t* stats) {
    if(!stats)return tsc_value_null();
    if(stats->object)return tsc_value_object(stats->object);
    fs_stats_realm_t* realm=tsc_realm_state_get(&fs_stats_realm_key);
    if(!realm) {
        realm=TSC_GC_MALLOC(sizeof(*realm));tsc_realm_state_set(&fs_stats_realm_key,realm);
        realm->prototype=tsc_value_object(tsc_object_new());realm->prototype_root=tsc_value_gc_root(realm->prototype);
        tsc_value_t method=tsc_value_function_named_kind(fs_stats_check_mode,NULL,NULL,1,tsc_str_from_lit("_checkModeProperty",18),TSC_FUNCTION_IDENTITY_BUILTIN);
        (void)tsc_value_define_property_desc(realm->prototype,tsc_str_from_lit("_checkModeProperty",18),method,true,true,true,true,true,true,true);
        for(size_t index=0;index<sizeof(fs_stats_members)/sizeof(fs_stats_members[0]);++index) {
            const fs_stats_member_t* member=&fs_stats_members[index];if(!member->kind&&!member->date)continue;
            tsc_str_t* name=tsc_str_from_cstr(member->name);
            method=tsc_value_function_named_kind(fs_stats_member_apply,NULL,(void*)member,0,member->date?tsc_str_from_lit("get",3):name,TSC_FUNCTION_IDENTITY_BUILTIN);
            if(member->date) {
                tsc_value_t descriptor=tsc_value_object(tsc_object_new());
                tsc_value_set_prop(descriptor,tsc_str_from_lit("get",3),method);
                method=tsc_value_function_named_kind(fs_stats_date_set,NULL,(void*)member,1,tsc_str_from_lit("set",3),TSC_FUNCTION_IDENTITY_BUILTIN);
                tsc_value_set_prop(descriptor,tsc_str_from_lit("set",3),method);
                tsc_value_set_prop(descriptor,tsc_str_from_lit("enumerable",10),tsc_value_bool(true));
                tsc_value_set_prop(descriptor,tsc_str_from_lit("configurable",12),tsc_value_bool(true));
                (void)tsc_value_define_property_descriptor(realm->prototype,name,descriptor);
            } else (void)tsc_value_define_property_desc(realm->prototype,name,method,true,true,true,true,true,true,true);
        }
    }
    stats->object=tsc_object_new_class(stats);stats->object->prototype=realm->prototype;stats->object->prototype_gc_root=realm->prototype_root;
    tsc_value_t object=tsc_value_object(stats->object);
    for(size_t index=0;index<sizeof(fs_stats_members)/sizeof(fs_stats_members[0]);++index) {
        const fs_stats_member_t* member=&fs_stats_members[index];if(member->kind||member->date)continue;
        tsc_value_t value=tsc_value_num(*(double*)((char*)stats+member->offset));
        (void)tsc_value_define_property_desc(object,tsc_str_from_cstr(member->name),value,true,true,true,true,true,true,true);
    }
    return object;
}

double fs_timespec_to_ms(time_t sec, long nsec) {
    return ((double)sec * 1000.0) + ((double)nsec / 1000000.0);
}

double fs_stat_atime_ms(const struct stat* st) {
#if defined(__APPLE__) && defined(__MACH__)
    return fs_timespec_to_ms(st->st_atimespec.tv_sec, st->st_atimespec.tv_nsec);
#else
    return fs_timespec_to_ms(st->st_atim.tv_sec, st->st_atim.tv_nsec);
#endif
}

double fs_stat_mtime_ms(const struct stat* st) {
#if defined(__APPLE__) && defined(__MACH__)
    return fs_timespec_to_ms(st->st_mtimespec.tv_sec, st->st_mtimespec.tv_nsec);
#else
    return fs_timespec_to_ms(st->st_mtim.tv_sec, st->st_mtim.tv_nsec);
#endif
}

double fs_stat_ctime_ms(const struct stat* st) {
#if defined(__APPLE__) && defined(__MACH__)
    return fs_timespec_to_ms(st->st_ctimespec.tv_sec, st->st_ctimespec.tv_nsec);
#else
    return fs_timespec_to_ms(st->st_ctim.tv_sec, st->st_ctim.tv_nsec);
#endif
}

double fs_stat_birthtime_ms(const struct stat* st) {
#if defined(__APPLE__) && defined(__MACH__)
    return fs_timespec_to_ms(st->st_birthtimespec.tv_sec, st->st_birthtimespec.tv_nsec);
#else
    return fs_stat_ctime_ms(st);
#endif
}

void fs_stats_fill(tsc_fs_stats_t* out, const struct stat* st) {
    out->object = NULL;
    out->dev = (double)st->st_dev;
    out->ino = (double)st->st_ino;
    out->size = (double)st->st_size;
    out->mode = (double)st->st_mode;
    out->nlink = (double)st->st_nlink;
    out->uid = (double)st->st_uid;
    out->gid = (double)st->st_gid;
    out->rdev = (double)st->st_rdev;
    out->blksize = (double)st->st_blksize;
    out->blocks = (double)st->st_blocks;
    out->atime_ms = fs_stat_atime_ms(st);
    out->mtime_ms = fs_stat_mtime_ms(st);
    out->ctime_ms = fs_stat_ctime_ms(st);
    out->birthtime_ms = fs_stat_birthtime_ms(st);
    fs_kind_from_mode(
        st->st_mode,
        &out->is_file,
        &out->is_directory,
        &out->is_symbolic_link,
        &out->is_block_device,
        &out->is_character_device,
        &out->is_fifo,
        &out->is_socket
    );
}

#ifdef TSC_HAS_LIBUV
static tsc_fs_stats_t* tsc_fs_stats_new(void) {
    return (tsc_fs_stats_t*)TSC_GC_MALLOC(sizeof(tsc_fs_stats_t));
}

static double fs_uv_timespec_to_ms(const tsc_uv_timespec_t* value) {
    return ((double)value->tv_sec * 1000.0) + ((double)value->tv_nsec / 1000000.0);
}

static void tsc_fs_stats_fill_uv(tsc_fs_stats_t* out, const tsc_uv_stat_t* st) {
    out->object = NULL;
    out->dev = (double)st->st_dev;
    out->ino = (double)st->st_ino;
    out->size = (double)st->st_size;
    out->mode = (double)st->st_mode;
    out->nlink = (double)st->st_nlink;
    out->uid = (double)st->st_uid;
    out->gid = (double)st->st_gid;
    out->rdev = (double)st->st_rdev;
    out->blksize = (double)st->st_blksize;
    out->blocks = (double)st->st_blocks;
    out->atime_ms = fs_uv_timespec_to_ms(&st->st_atim);
    out->mtime_ms = fs_uv_timespec_to_ms(&st->st_mtim);
    out->ctime_ms = fs_uv_timespec_to_ms(&st->st_ctim);
    out->birthtime_ms = fs_uv_timespec_to_ms(&st->st_birthtim);
    fs_kind_from_mode(
        (mode_t)st->st_mode,
        &out->is_file,
        &out->is_directory,
        &out->is_symbolic_link,
        &out->is_block_device,
        &out->is_character_device,
        &out->is_fifo,
        &out->is_socket
    );
}
#endif

tsc_fs_dirent_t* fs_dirent_from_path(const char* dir_path, const char* name) {
    tsc_fs_dirent_t* out = (tsc_fs_dirent_t*)TSC_GC_MALLOC(sizeof(tsc_fs_dirent_t));
    out->name = tsc_str_from_cstr(name);
    out->parent_path = tsc_str_from_cstr(dir_path);
    out->is_file = false;
    out->is_directory = false;
    out->is_symbolic_link = false;
    out->is_block_device = false;
    out->is_character_device = false;
    out->is_fifo = false;
    out->is_socket = false;

    size_t dir_len = strlen(dir_path);
    size_t name_len = strlen(name);
    bool need_slash = dir_len > 0 && dir_path[dir_len - 1] != '/';
    char* full = (char*)malloc(dir_len + (need_slash ? 1 : 0) + name_len + 1);
    memcpy(full, dir_path, dir_len);
    size_t pos = dir_len;
    if (need_slash) full[pos++] = '/';
    memcpy(full + pos, name, name_len);
    full[pos + name_len] = '\0';

    struct stat st;
    if (lstat(full, &st) == 0) {
        fs_kind_from_mode(
            st.st_mode,
            &out->is_file,
            &out->is_directory,
            &out->is_symbolic_link,
            &out->is_block_device,
            &out->is_character_device,
            &out->is_fifo,
            &out->is_socket
        );
    }
    free(full);
    return out;
}

#ifndef TSC_UV_DIRENT_FILE
#define TSC_UV_DIRENT_FILE 1
#define TSC_UV_DIRENT_DIR 2
#define TSC_UV_DIRENT_LINK 3
#define TSC_UV_DIRENT_FIFO 4
#define TSC_UV_DIRENT_SOCKET 5
#define TSC_UV_DIRENT_CHAR 6
#define TSC_UV_DIRENT_BLOCK 7
#endif

tsc_fs_dirent_t* fs_dirent_from_uv(const char* dir_path, const char* name, int type) {
    if (type == 0) return fs_dirent_from_path(dir_path, name);
    tsc_fs_dirent_t* out = (tsc_fs_dirent_t*)TSC_GC_MALLOC(sizeof(tsc_fs_dirent_t));
    out->name = tsc_str_from_cstr(name);
    out->parent_path = tsc_str_from_cstr(dir_path);
    out->is_file = type == TSC_UV_DIRENT_FILE;
    out->is_directory = type == TSC_UV_DIRENT_DIR;
    out->is_symbolic_link = type == TSC_UV_DIRENT_LINK;
    out->is_block_device = type == TSC_UV_DIRENT_BLOCK;
    out->is_character_device = type == TSC_UV_DIRENT_CHAR;
    out->is_fifo = type == TSC_UV_DIRENT_FIFO;
    out->is_socket = type == TSC_UV_DIRENT_SOCKET;
    return out;
}

char* fs_join_path(const char* left, const char* right) {
    size_t left_len = strlen(left);
    size_t right_len = strlen(right);
    bool need_slash = left_len > 0 && left[left_len - 1] != '/';
    char* out = (char*)malloc(left_len + (need_slash ? 1 : 0) + right_len + 1);
    memcpy(out, left, left_len);
    size_t pos = left_len;
    if (need_slash) out[pos++] = '/';
    memcpy(out + pos, right, right_len);
    out[pos + right_len] = '\0';
    return out;
}

tsc_str_t* tsc_fs_read_file_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    FILE* f = fopen(p, "rb");
    free(p);
    if (!f) {
        tsc_throw_str(tsc_str_from_cstr("fs.readFileSync: could not open file"));
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); tsc_throw_str(tsc_str_from_cstr("fs.readFileSync: seek")); return NULL; }
    tsc_str_t* s = str_alloc((size_t)n);
    size_t rd = fread((char*)s->data, 1, (size_t)n, f);
    fclose(f);
    s->len = rd;
    ((char*)s->data)[rd] = '\0';
    return s;
}

tsc_buffer_t* tsc_fs_read_file_buffer_sync(const tsc_str_t* path) {
    return tsc_buffer_from_str(tsc_fs_read_file_sync(path), NULL);
}

static void fs_write_bytes_flags(const tsc_str_t* path,const uint8_t* data,size_t length,int flags,double file_mode,bool flush,const char* label) {
    char* name=tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);mode_t mode=file_mode<0?(mode_t)0666:(mode_t)file_mode;
    int fd=open(name,flags,mode);free(name);
    if(fd<0)tsc_throw_str(tsc_str_from_cstr(errno==EEXIST?"fs.writeFileSync: file already exists":label));
    size_t offset=0;
    while(offset<length){ssize_t written=write(fd,data+offset,length-offset);if(written<0&&errno==EINTR)continue;if(written<=0){close(fd);tsc_throw_str(tsc_str_from_cstr("fs.writeFileSync: could not write file"));}offset+=(size_t)written;}
    if(flush&&fsync(fd)!=0){close(fd);tsc_throw_str(tsc_str_from_cstr("fs.writeFileSync: could not flush file"));}
    if(close(fd)!=0)tsc_throw_str(tsc_str_from_cstr("fs.writeFileSync: could not close file"));
}
void fs_write_bytes_opts_mode(const tsc_str_t* path,const uint8_t* data,size_t length,bool append,bool exclusive,bool update,double mode,bool flush,const char* label) {
    fs_write_bytes_flags(path,data,length,fs_write_mode_flags(append,exclusive,update),mode,flush,label);
}
void tsc_fs_write_file_buffer_flags_sync(const tsc_str_t* path,const tsc_buffer_t* data,int flags,double mode,bool flush) {
    fs_write_bytes_flags(path,data->data,data->len,flags,mode,flush,"fs.writeFileSync: could not open");
}

void fs_write_bytes_opts(const tsc_str_t* path, const uint8_t* data, size_t len, bool append, bool exclusive, const char* label) {
    fs_write_bytes_opts_mode(path, data, len, append, exclusive, false, -1.0, false, label);
}

void fs_write_bytes(const tsc_str_t* path, const uint8_t* data, size_t len, const char* mode, const char* label) {
    fs_write_bytes_opts(path, data, len, mode[0] == 'a', false, label);
}

void tsc_fs_write_file_sync(const tsc_str_t* path, const tsc_str_t* data) {
    fs_write_bytes(path, (const uint8_t*)data->data, data->len, "wb", "fs.writeFileSync: could not open");
}

void tsc_fs_write_file_buffer_sync(const tsc_str_t* path, const tsc_buffer_t* data) {
    fs_write_bytes(path, data->data, data->len, "wb", "fs.writeFileSync: could not open");
}

void tsc_fs_write_file_sync_opts(const tsc_str_t* path, const tsc_str_t* data, bool append, bool exclusive) {
    fs_write_bytes_opts(path, (const uint8_t*)data->data, data->len, append, exclusive, "fs.writeFileSync: could not open");
}

void tsc_fs_write_file_buffer_sync_opts(const tsc_str_t* path, const tsc_buffer_t* data, bool append, bool exclusive) {
    fs_write_bytes_opts(path, data->data, data->len, append, exclusive, "fs.writeFileSync: could not open");
}

void tsc_fs_write_file_sync_opts_mode(const tsc_str_t* path, const tsc_str_t* data, bool append, bool exclusive, bool update, double mode, bool flush) {
    fs_write_bytes_opts_mode(path, (const uint8_t*)data->data, data->len, append, exclusive, update, mode, flush, "fs.writeFileSync: could not open");
}

void tsc_fs_write_file_buffer_sync_opts_mode(const tsc_str_t* path, const tsc_buffer_t* data, bool append, bool exclusive, bool update, double mode, bool flush) {
    fs_write_bytes_opts_mode(path, data->data, data->len, append, exclusive, update, mode, flush, "fs.writeFileSync: could not open");
}

void tsc_fs_append_file_sync(const tsc_str_t* path, const tsc_str_t* data) {
    fs_write_bytes(path, (const uint8_t*)data->data, data->len, "ab", "fs.appendFileSync: could not open");
}

void tsc_fs_append_file_buffer_sync(const tsc_str_t* path, const tsc_buffer_t* data) {
    fs_write_bytes(path, data->data, data->len, "ab", "fs.appendFileSync: could not open");
}

bool tsc_fs_exists_sync(const tsc_str_t* path) {
    if (!tsc_os_text_valid(path)) return false;
    char* p = cstr_dup(path);
    struct stat st;
    int r = stat(p, &st);
    free(p);
    return r == 0;
}

bool tsc_fs_exists_sync_value(tsc_value_t value) {
    TSC_TRY_FRAME(frame);
    tsc_try_push(&frame);
    if (setjmp(frame.jb)) {
        tsc_try_pop();
        return false;
    }
    bool result = tsc_fs_exists_sync(tsc_url_file_path_value(value));
    tsc_try_pop();
    return result;
}

tsc_fs_stats_t* tsc_fs_stat_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    struct stat st;
    int r = stat(p, &st);
    free(p);
    if (r != 0) {
        tsc_throw_str(tsc_str_from_cstr("fs.statSync: could not stat path"));
        return NULL;
    }
    tsc_fs_stats_t* out = (tsc_fs_stats_t*)TSC_GC_MALLOC(sizeof(tsc_fs_stats_t));
    fs_stats_fill(out, &st);
    return out;
}

tsc_fs_stats_t* tsc_fs_stat_sync_no_throw(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    struct stat st;
    int r = stat(p, &st);
    int err = errno;
    free(p);
    if (r != 0) {
        if (err == ENOENT || err == ENOTDIR) return NULL;
        tsc_throw_str(tsc_str_from_cstr("fs.statSync: could not stat path"));
        return NULL;
    }
    tsc_fs_stats_t* out = (tsc_fs_stats_t*)TSC_GC_MALLOC(sizeof(tsc_fs_stats_t));
    fs_stats_fill(out, &st);
    return out;
}

tsc_value_t tsc_fs_statfs_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    struct statvfs st;
    int r = statvfs(p, &st);
    free(p);
    if (r != 0) {
        tsc_throw_str(tsc_str_from_cstr("fs.statfsSync: could not statfs path"));
        return tsc_value_undefined();
    }
    tsc_object_t* out = tsc_object_new();
    tsc_object_set(out, tsc_str_from_lit("bsize", 5), tsc_value_num((double)st.f_bsize));
    tsc_object_set(out, tsc_str_from_lit("frsize", 6), tsc_value_num((double)st.f_frsize));
    tsc_object_set(out, tsc_str_from_lit("blocks", 6), tsc_value_num((double)st.f_blocks));
    tsc_object_set(out, tsc_str_from_lit("bfree", 5), tsc_value_num((double)st.f_bfree));
    tsc_object_set(out, tsc_str_from_lit("bavail", 6), tsc_value_num((double)st.f_bavail));
    tsc_object_set(out, tsc_str_from_lit("files", 5), tsc_value_num((double)st.f_files));
    tsc_object_set(out, tsc_str_from_lit("ffree", 5), tsc_value_num((double)st.f_ffree));
    return tsc_value_object(out);
}

tsc_fs_stats_t* tsc_fs_lstat_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    struct stat st;
    int r = lstat(p, &st);
    free(p);
    if (r != 0) {
        tsc_throw_str(tsc_str_from_cstr("fs.lstatSync: could not stat path"));
        return NULL;
    }
    tsc_fs_stats_t* out = (tsc_fs_stats_t*)TSC_GC_MALLOC(sizeof(tsc_fs_stats_t));
    fs_stats_fill(out, &st);
    return out;
}

tsc_fs_stats_t* tsc_fs_lstat_sync_no_throw(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    struct stat st;
    int r = lstat(p, &st);
    int err = errno;
    free(p);
    if (r != 0) {
        if (err == ENOENT || err == ENOTDIR) return NULL;
        tsc_throw_str(tsc_str_from_cstr("fs.lstatSync: could not stat path"));
        return NULL;
    }
    tsc_fs_stats_t* out = (tsc_fs_stats_t*)TSC_GC_MALLOC(sizeof(tsc_fs_stats_t));
    fs_stats_fill(out, &st);
    return out;
}

tsc_fs_stats_t* tsc_fs_fstat_sync(double fd) {
    int fd_int = (int)fd;
    struct stat st;
    if (fstat(fd_int, &st) != 0) {
        tsc_throw_str(tsc_str_from_cstr("fs.fstatSync: could not stat file descriptor"));
        return NULL;
    }
    tsc_fs_stats_t* out = (tsc_fs_stats_t*)TSC_GC_MALLOC(sizeof(tsc_fs_stats_t));
    fs_stats_fill(out, &st);
    return out;
}

#ifndef TSC_HAS_LIBUV
typedef struct {
    tsc_promise_t* promise;
    tsc_fs_stats_t* stats;
    tsc_str_t* error;
} tsc_fs_stats_async_task_t;

static void tsc_fs_stats_async_worker(void* env) {
    tsc_fs_stats_async_task_t* task = (tsc_fs_stats_async_task_t*)env;
    if (task->error) {
        tsc_promise_reject_in_place(task->promise, tsc_value_string(task->error));
    } else {
        tsc_promise_fulfill_in_place(task->promise, task->stats?tsc_value_fs_stats(task->stats):tsc_value_undefined());
    }
}

static tsc_promise_t* tsc_fs_promises_stats_async(const tsc_str_t* path, bool throw_if_no_entry, bool lstat) {
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_stats_async_task_t* task = (tsc_fs_stats_async_task_t*)TSC_GC_MALLOC(sizeof(tsc_fs_stats_async_task_t));
    task->promise = promise;
    task->stats = NULL;
    task->error = NULL;

    TSC_TRY_FRAME(frame);
    tsc_try_push(&frame);
    if (setjmp(frame.jb) == 0) {
        task->stats = lstat
            ? (throw_if_no_entry ? tsc_fs_lstat_sync(path) : tsc_fs_lstat_sync_no_throw(path))
            : (throw_if_no_entry ? tsc_fs_stat_sync(path) : tsc_fs_stat_sync_no_throw(path));
        tsc_try_pop();
    } else {
        task->error = tsc_current_error();
    }
    tsc_set_immediate(tsc_fs_stats_async_worker, task);
    return promise;
}

tsc_promise_t* tsc_fs_promises_stat_async(const tsc_str_t* path, bool throw_if_no_entry, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    (void)signal;
    return tsc_fs_promises_stats_async(path, throw_if_no_entry, false);
}

tsc_promise_t* tsc_fs_promises_lstat_async(const tsc_str_t* path, bool throw_if_no_entry, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    (void)signal;
    return tsc_fs_promises_stats_async(path, throw_if_no_entry, true);
}
#endif

tsc_str_t* tsc_fs_realpath_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    char* resolved = realpath(p, NULL);
    free(p);
    if (!resolved) {
        tsc_throw_str(tsc_str_from_cstr("fs.realpathSync: could not resolve path"));
        return NULL;
    }
    tsc_str_t* out = tsc_str_from_cstr(resolved);
    free(resolved);
    return out;
}

tsc_str_t* tsc_fs_readlink_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    size_t cap = PATH_MAX > 0 ? (size_t)PATH_MAX : 4096;
    for (;;) {
        char* buf = (char*)malloc(cap);
        ssize_t n = readlink(p, buf, cap);
        if (n < 0) {
            free(buf);
            free(p);
            tsc_throw_str(tsc_str_from_cstr("fs.readlinkSync: could not read link"));
            return NULL;
        }
        if ((size_t)n < cap) {
            tsc_str_t* out = str_alloc((size_t)n);
            memcpy((char*)out->data, buf, (size_t)n);
            free(buf);
            free(p);
            return out;
        }
        free(buf);
        if (cap >= (1u << 20)) {
            free(p);
            tsc_throw_str(tsc_str_from_cstr("fs.readlinkSync: link target too long"));
            return NULL;
        }
        cap *= 2;
    }
}

void tsc_fs_symlink_sync(const tsc_str_t* target, const tsc_str_t* path) {
    char* t = tsc_os_cstr(target, "argument 'target'", TSC_OS_TEXT_PATH);
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r = symlink(t, p);
    free(t);
    free(p);
    if (r != 0) {
        tsc_throw_str(tsc_str_from_cstr("fs.symlinkSync: could not create link"));
    }
}

void tsc_fs_link_sync(const tsc_str_t* existing_path, const tsc_str_t* new_path) {
    char* oldp = tsc_os_cstr(existing_path, "argument 'existingPath'", TSC_OS_TEXT_PATH);
    char* newp = tsc_os_cstr(new_path, "argument 'newPath'", TSC_OS_TEXT_PATH);
    int r = link(oldp, newp);
    free(oldp);
    free(newp);
    if (r != 0) {
        tsc_throw_str(tsc_str_from_cstr("fs.linkSync: could not create link"));
    }
}

tsc_str_t* tsc_fs_mkdtemp_sync(const tsc_str_t* prefix) {
    char* p = tsc_os_cstr(prefix, "argument 'prefix'", TSC_OS_TEXT_PATH);
    size_t len = strlen(p);
    char* tmpl = (char*)malloc(len + 7);
    memcpy(tmpl, p, len);
    memcpy(tmpl + len, "XXXXXX", 7);
    free(p);
    char* made = mkdtemp(tmpl);
    if (!made) {
        free(tmpl);
        tsc_throw_str(tsc_str_from_cstr("fs.mkdtempSync: could not create directory"));
        return NULL;
    }
    tsc_str_t* out = tsc_str_from_cstr(made);
    free(tmpl);
    return out;
}

void tsc_fs_truncate_sync(const tsc_str_t* path, double len) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    off_t n = len < 0 ? 0 : (off_t)len;
    int r = truncate(p, n);
    free(p);
    if (r != 0) {
        tsc_throw_str(tsc_str_from_cstr("fs.truncateSync: could not truncate path"));
    }
}

struct timespec fs_seconds_to_timespec(double seconds) {
    if (isnan(seconds) || isinf(seconds)) seconds = 0.0;
    double whole = floor(seconds);
    double fraction = seconds - whole;
    long nsec = (long)floor((fraction * 1000000000.0) + 0.5);
    time_t sec = (time_t)whole;
    if (nsec >= 1000000000L) {
        sec += 1;
        nsec -= 1000000000L;
    }
    if (nsec < 0) {
        sec -= 1;
        nsec += 1000000000L;
    }
    struct timespec out;
    out.tv_sec = sec;
    out.tv_nsec = nsec;
    return out;
}

void fs_utimes_path_sync(const tsc_str_t* path, double atime, double mtime, int flags, const char* message) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    struct timespec times[2];
    times[0] = fs_seconds_to_timespec(atime);
    times[1] = fs_seconds_to_timespec(mtime);
    int r = utimensat(AT_FDCWD, p, times, flags);
    free(p);
    if (r != 0) {
        tsc_throw_str(tsc_str_from_cstr(message));
    }
}

void tsc_fs_utimes_sync(const tsc_str_t* path, double atime, double mtime) {
    fs_utimes_path_sync(path, atime, mtime, 0, "fs.utimesSync: could not update timestamps");
}

void tsc_fs_lutimes_sync(const tsc_str_t* path, double atime, double mtime) {
    fs_utimes_path_sync(path, atime, mtime, AT_SYMLINK_NOFOLLOW, "fs.lutimesSync: could not update symlink timestamps");
}

void tsc_fs_chown_sync(const tsc_str_t* path, double uid, double gid) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r = chown(p, (uid_t)uid, (gid_t)gid);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.chownSync: could not change ownership"));
}

void tsc_fs_lchown_sync(const tsc_str_t* path, double uid, double gid) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r = lchown(p, (uid_t)uid, (gid_t)gid);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.lchownSync: could not change ownership"));
}

double tsc_fs_stats_dev(const tsc_fs_stats_t* st) {
    return st ? st->dev : 0.0;
}

double tsc_fs_stats_ino(const tsc_fs_stats_t* st) {
    return st ? st->ino : 0.0;
}

double tsc_fs_stats_size(const tsc_fs_stats_t* st) {
    return st ? st->size : 0.0;
}

double tsc_fs_stats_mode(const tsc_fs_stats_t* st) {
    return st ? st->mode : 0.0;
}

double tsc_fs_stats_nlink(const tsc_fs_stats_t* st) {
    return st ? st->nlink : 0.0;
}

double tsc_fs_stats_uid(const tsc_fs_stats_t* st) {
    return st ? st->uid : 0.0;
}

double tsc_fs_stats_gid(const tsc_fs_stats_t* st) {
    return st ? st->gid : 0.0;
}

double tsc_fs_stats_rdev(const tsc_fs_stats_t* st) {
    return st ? st->rdev : 0.0;
}

double tsc_fs_stats_blksize(const tsc_fs_stats_t* st) {
    return st ? st->blksize : 0.0;
}

double tsc_fs_stats_blocks(const tsc_fs_stats_t* st) {
    return st ? st->blocks : 0.0;
}

double tsc_fs_stats_atime_ms(const tsc_fs_stats_t* st) {
    return st ? st->atime_ms : 0.0;
}

double tsc_fs_stats_mtime_ms(const tsc_fs_stats_t* st) {
    return st ? st->mtime_ms : 0.0;
}

double tsc_fs_stats_ctime_ms(const tsc_fs_stats_t* st) {
    return st ? st->ctime_ms : 0.0;
}

double tsc_fs_stats_birthtime_ms(const tsc_fs_stats_t* st) {
    return st ? st->birthtime_ms : 0.0;
}

bool tsc_fs_stats_is_file(const tsc_fs_stats_t* st) {
    return st ? st->is_file : false;
}

bool tsc_fs_stats_is_directory(const tsc_fs_stats_t* st) {
    return st ? st->is_directory : false;
}

bool tsc_fs_stats_is_symbolic_link(const tsc_fs_stats_t* st) {
    return st ? st->is_symbolic_link : false;
}

bool tsc_fs_stats_is_block_device(const tsc_fs_stats_t* st) {
    return st ? st->is_block_device : false;
}

bool tsc_fs_stats_is_character_device(const tsc_fs_stats_t* st) {
    return st ? st->is_character_device : false;
}

bool tsc_fs_stats_is_fifo(const tsc_fs_stats_t* st) {
    return st ? st->is_fifo : false;
}

bool tsc_fs_stats_is_socket(const tsc_fs_stats_t* st) {
    return st ? st->is_socket : false;
}

static tsc_value_t tsc_fs_dirent_value(tsc_fs_dirent_t* ent, const tsc_str_t* encoding) {
    if(!ent)return tsc_value_null();if(ent->object)return tsc_value_object(ent->object);
    void* volatile backend_root=ent;
    tsc_value_t name=tsc_value_string(ent->name);
    if(encoding) {
        tsc_buffer_t* buffer=tsc_buffer_from_str(ent->name,NULL);
        name=str_lit_eq(encoding,"buffer")?tsc_value_buffer(buffer):tsc_value_string(tsc_buffer_to_string(buffer,encoding));
    }
    double type=0;
#define TSC_FS_DIRENT_METHOD(method, field, kind) if(ent->field)type=kind;
#include "tsc_fs_dirent.def"
#undef TSC_FS_DIRENT_METHOD
    tsc_value_t value=tsc_fs_dirent_create_value(name,tsc_value_num(type),tsc_value_string(ent->parent_path));
    ent->object=tsc_value_gc_root(value);(void)backend_root;return value;
}

typedef struct tsc_fs_dir_frame {
    DIR* dir;
    char* path;
    tsc_array_t* pending;
    size_t pending_index;
} tsc_fs_dir_frame_t;

typedef struct tsc_fs_dir_waiter {
    tsc_promise_t* promise;
    bool iterator;
} tsc_fs_dir_waiter_t;

#ifdef TSC_HAS_LIBUV
typedef struct tsc_fs_dir_uv_frame {
    tsc_uv_dir_t* dir;
    char* path;
    tsc_array_t* entries;
    tsc_array_t* entry_dirents;
    size_t entry_index;
} tsc_fs_dir_uv_frame_t;
#endif

typedef struct tsc_fs_dir {
#ifdef TSC_HAS_LIBUV
    /* Keep the request first: libuv callbacks recover the owning Dir from it. */
    tsc_uv_fs_t uv_req;
#endif
    DIR* dir;
    tsc_str_t* path;
    char* current_path;
    bool recursive;
    tsc_str_t* encoding;
    size_t buffer_size;
    bool closed;
    bool exhausted;
    tsc_array_t* pending;
    size_t pending_index;
    tsc_array_t* frames;
    tsc_value_t value;
#ifdef TSC_HAS_LIBUV
    bool uv_backend;
    tsc_uv_dir_t* uv_dir;
    tsc_uv_dirent_t* uv_dirents;
    size_t uv_dirent_capacity;
    tsc_array_t* uv_entries;
    tsc_array_t* uv_entry_dirents;
    size_t uv_entry_index;
    tsc_array_t* uv_frames;
    tsc_array_t* uv_waiters;
    tsc_array_t* uv_close_waiters;
    bool uv_req_pending;
    bool uv_child_open_pending;
    bool uv_close_requested;
    bool uv_close_started;
    struct tsc_fs_dir* uv_next;
    bool uv_listed;
#endif
} tsc_fs_dir_t;

static tsc_array_t* tsc_fs_dir_pending_new(size_t buffer_size) {
    size_t initial_cap = buffer_size < 32 ? buffer_size : 32;
    if (initial_cap == 0) initial_cap = 1;
    return tsc_array_new(sizeof(char*), initial_cap);
}

static void tsc_fs_dir_pending_clear(tsc_array_t* pending, size_t pending_index) {
    if (!pending) return;
    for (size_t i = pending_index; i < pending->len; i++) {
        char* name = TSC_ARR(char*, pending, i);
        free(name);
    }
    pending->len = 0;
}

#ifdef TSC_HAS_LIBUV
#define TSC_FS_DIR_UV_MAX_BATCH ((size_t)4096)

typedef struct tsc_fs_dir_open_async {
    tsc_uv_fs_t req;
    tsc_promise_t* promise;
    struct tsc_fs_dir* state;
    char* path;
    tsc_str_t* encoding;
    size_t buffer_size;
    bool recursive;
    tsc_value_t signal;
    bool aborted;
    bool req_pending;
    struct tsc_fs_dir_open_async* next;
} tsc_fs_dir_open_async_t;

static tsc_fs_dir_open_async_t* g_tsc_fs_dir_open_async = NULL;
static tsc_fs_dir_t* g_tsc_fs_dir_uv_pending = NULL;

static void tsc_fs_dir_uv_pump(tsc_fs_dir_t* state);
static void tsc_fs_dir_uv_close_start(tsc_fs_dir_t* state);
static void tsc_fs_dir_open_async_cb(tsc_uv_fs_t* req);
static void tsc_fs_dir_uv_start_child(tsc_fs_dir_t* state, tsc_fs_dirent_t* dirent);

static bool tsc_fs_dir_libuv_pending(void) {
    return g_tsc_fs_dir_open_async != NULL || g_tsc_fs_dir_uv_pending != NULL;
}

static void tsc_fs_dir_uv_add_pending(tsc_fs_dir_t* state) {
    if (!state || state->uv_listed) return;
    state->uv_next = g_tsc_fs_dir_uv_pending;
    g_tsc_fs_dir_uv_pending = state;
    state->uv_listed = true;
}

static void tsc_fs_dir_uv_remove_pending(tsc_fs_dir_t* state) {
    if (!state || !state->uv_listed) return;
    tsc_fs_dir_t** cursor = &g_tsc_fs_dir_uv_pending;
    while (*cursor) {
        if (*cursor == state) {
            *cursor = state->uv_next;
            state->uv_next = NULL;
            state->uv_listed = false;
            return;
        }
        cursor = &(*cursor)->uv_next;
    }
    state->uv_listed = false;
}

static tsc_value_t tsc_fs_dir_uv_error(const char* message) {
    return tsc_value_string(tsc_str_from_cstr(message));
}

static void tsc_fs_dir_uv_entries_clear(tsc_fs_dir_t* state) {
    if (!state) return;
    if (state->uv_entries) state->uv_entries->len = 0;
    if (state->uv_entry_dirents) state->uv_entry_dirents->len = 0;
    state->uv_entry_index = 0;
}

static bool tsc_fs_dir_uv_has_entries(const tsc_fs_dir_t* state) {
    return state && state->uv_entries && state->uv_entry_index < state->uv_entries->len;
}

static tsc_value_t tsc_fs_dir_uv_take_entry(tsc_fs_dir_t* state, tsc_fs_dirent_t** out_dirent) {
    if (out_dirent) *out_dirent = NULL;
    if (!tsc_fs_dir_uv_has_entries(state)) return tsc_value_null();
    size_t index = state->uv_entry_index++;
    tsc_value_t value = TSC_ARR(tsc_value_t, state->uv_entries, index);
    if (out_dirent && state->uv_entry_dirents && index < state->uv_entry_dirents->len) {
        *out_dirent = TSC_ARR(tsc_fs_dirent_t*, state->uv_entry_dirents, index);
    }
    if (state->uv_entry_index == state->uv_entries->len) {
        state->uv_entries->len = 0;
        if (state->uv_entry_dirents) state->uv_entry_dirents->len = 0;
        state->uv_entry_index = 0;
    }
    return value;
}

static tsc_fs_dir_waiter_t tsc_fs_dir_uv_pop_waiter(tsc_fs_dir_t* state) {
    tsc_fs_dir_waiter_t waiter = { NULL, false };
    if (!state || !state->uv_waiters || state->uv_waiters->len == 0) return waiter;
    waiter = TSC_ARR(tsc_fs_dir_waiter_t, state->uv_waiters, 0);
    for (size_t i = 1; i < state->uv_waiters->len; i++) {
        TSC_ARR(tsc_fs_dir_waiter_t, state->uv_waiters, i - 1) = TSC_ARR(tsc_fs_dir_waiter_t, state->uv_waiters, i);
    }
    state->uv_waiters->len--;
    return waiter;
}

static void tsc_fs_dir_uv_reject_waiters(tsc_fs_dir_t* state, const char* message) {
    if (!state || !state->uv_waiters) return;
    while (state->uv_waiters->len > 0) {
        tsc_fs_dir_waiter_t waiter = tsc_fs_dir_uv_pop_waiter(state);
        if (!waiter.promise) continue;
        tsc_promise_reject_in_place(waiter.promise, tsc_fs_dir_uv_error(message));
    }
}

static bool tsc_fs_dir_uv_ensure_buffer(tsc_fs_dir_t* state) {
    if (!state) return false;
    if (!state->uv_dirent_capacity) {
        state->uv_dirent_capacity = state->buffer_size < TSC_FS_DIR_UV_MAX_BATCH
            ? state->buffer_size
            : TSC_FS_DIR_UV_MAX_BATCH;
        if (state->uv_dirent_capacity == 0) state->uv_dirent_capacity = 1;
    }
    if (!state->uv_dirents) {
        state->uv_dirents = (tsc_uv_dirent_t*)calloc(state->uv_dirent_capacity, sizeof(tsc_uv_dirent_t));
        if (!state->uv_dirents) return false;
    }
    if (!state->uv_entries) {
        state->uv_entries = tsc_array_new(sizeof(tsc_value_t), state->uv_dirent_capacity);
    }
    if (!state->uv_entry_dirents) {
        state->uv_entry_dirents = tsc_array_new(sizeof(tsc_fs_dirent_t*), state->uv_dirent_capacity);
    }
    return true;
}

static void tsc_fs_dir_uv_fill_entries(tsc_fs_dir_t* state, size_t count) {
    tsc_fs_dir_uv_entries_clear(state);
    const char* parent_path = state->current_path
        ? state->current_path
        : (state->path ? state->path->data : "");
    for (size_t i = 0; i < count; i++) {
        tsc_uv_dirent_t* entry = &state->uv_dirents[i];
        if (!entry->name) continue;
        tsc_fs_dirent_t* dirent = fs_dirent_from_uv(parent_path, entry->name, entry->type);
        tsc_value_t value = tsc_fs_dirent_value(dirent, state->encoding);
        tsc_array_push_raw(state->uv_entries, &value);
        tsc_array_push_raw(state->uv_entry_dirents, &dirent);
    }
}

static bool tsc_fs_dir_uv_close_handle_sync(tsc_fs_dir_t* state, tsc_uv_dir_t* dir) {
    if (!state || !dir) return true;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_closedir(g_tsc_fs_uv_loop, &state->uv_req, dir, NULL);
    ssize_t result = rc < 0 ? (ssize_t)rc : uv_fs_get_result(&state->uv_req);
    uv_fs_req_cleanup(&state->uv_req);
    return result >= 0;
}

static bool tsc_fs_dir_uv_close_frames_sync(tsc_fs_dir_t* state) {
    if (!state || !state->uv_frames) return true;
    bool success = true;
    while (state->uv_frames->len > 0) {
        tsc_fs_dir_uv_frame_t frame = TSC_ARR(
            tsc_fs_dir_uv_frame_t,
            state->uv_frames,
            state->uv_frames->len - 1
        );
        state->uv_frames->len--;
        if (!tsc_fs_dir_uv_close_handle_sync(state, frame.dir)) success = false;
        free(frame.path);
    }
    return success;
}

static void tsc_fs_dir_uv_push_child(
    tsc_fs_dir_t* state,
    tsc_uv_dir_t* child,
    char* child_path
) {
    if (!state || !child || !child_path) return;
    if (!state->uv_frames) state->uv_frames = tsc_array_new(sizeof(tsc_fs_dir_uv_frame_t), 4);
    tsc_fs_dir_uv_frame_t frame;
    frame.dir = state->uv_dir;
    frame.path = state->current_path;
    frame.entries = state->uv_entries;
    frame.entry_dirents = state->uv_entry_dirents;
    frame.entry_index = state->uv_entry_index;
    tsc_array_push_raw(state->uv_frames, &frame);
    state->uv_dir = child;
    state->current_path = child_path;
    state->uv_entries = NULL;
    state->uv_entry_dirents = NULL;
    state->uv_entry_index = 0;
    state->exhausted = false;
}

/* A recursive child has its own libuv directory handle. Close it synchronously
 * at EOF before restoring the parent's handle, just as the POSIX traversal
 * closes each exhausted frame before continuing depth-first. */
static bool tsc_fs_dir_uv_restore_parent(tsc_fs_dir_t* state) {
    if (!state || !state->recursive || !state->uv_frames || state->uv_frames->len == 0) {
        return false;
    }
    if (state->uv_dir) {
        (void)tsc_fs_dir_uv_close_handle_sync(state, state->uv_dir);
        state->uv_dir = NULL;
    }
    free(state->current_path);
    state->current_path = NULL;
    tsc_fs_dir_uv_entries_clear(state);

    tsc_fs_dir_uv_frame_t frame = TSC_ARR(
        tsc_fs_dir_uv_frame_t,
        state->uv_frames,
        state->uv_frames->len - 1
    );
    state->uv_frames->len--;
    state->uv_dir = frame.dir;
    state->current_path = frame.path;
    state->uv_entries = frame.entries;
    state->uv_entry_dirents = frame.entry_dirents;
    state->uv_entry_index = frame.entry_index;
    state->exhausted = false;
    return true;
}

static void tsc_fs_dir_uv_descend_sync(tsc_fs_dir_t* state, tsc_fs_dirent_t* dirent) {
    if (!state || !state->recursive || !state->uv_dir || !(dirent && dirent->is_directory)) return;
    const char* parent_path = state->current_path
        ? state->current_path
        : (state->path ? state->path->data : "");
    char* child_path = fs_join_path_cstr(parent_path, dirent->name->data);
    if (!child_path) return;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_opendir(g_tsc_fs_uv_loop, &state->uv_req, child_path, NULL);
    ssize_t result = rc < 0 ? (ssize_t)rc : uv_fs_get_result(&state->uv_req);
    tsc_uv_dir_t* child = rc < 0 ? NULL : (tsc_uv_dir_t*)uv_fs_get_ptr(&state->uv_req);
    uv_fs_req_cleanup(&state->uv_req);
    if (result >= 0 && child) {
        tsc_fs_dir_uv_push_child(state, child, child_path);
        return;
    }
    free(child_path);
}

static tsc_value_t tsc_fs_dir_uv_take_entry_sync(tsc_fs_dir_t* state) {
    tsc_fs_dirent_t* dirent = NULL;
    tsc_value_t value = tsc_fs_dir_uv_take_entry(state, &dirent);
    if (state && state->recursive && dirent && (dirent && dirent->is_directory)) {
        tsc_fs_dir_uv_descend_sync(state, dirent);
    }
    return value;
}

static void tsc_fs_dir_uv_fulfill_close_waiters(tsc_fs_dir_t* state, bool success) {
    if (!state || !state->uv_close_waiters) return;
    while (state->uv_close_waiters->len > 0) {
        tsc_promise_t* promise = TSC_ARR(tsc_promise_t*, state->uv_close_waiters, 0);
        for (size_t i = 1; i < state->uv_close_waiters->len; i++) {
            TSC_ARR(tsc_promise_t*, state->uv_close_waiters, i - 1) = TSC_ARR(tsc_promise_t*, state->uv_close_waiters, i);
        }
        state->uv_close_waiters->len--;
        if (!promise) continue;
        if (success) tsc_promise_fulfill_in_place(promise, tsc_value_undefined());
        else tsc_promise_reject_in_place(promise, tsc_fs_dir_uv_error("fs.Dir.close: could not close dir"));
    }
}

static void tsc_fs_dir_uv_finish_close(tsc_fs_dir_t* state, bool success) {
    if (!state) return;
    bool frames_closed = tsc_fs_dir_uv_close_frames_sync(state);
    success = success && frames_closed;
    state->uv_req_pending = false;
    state->uv_close_started = false;
    state->uv_close_requested = true;
    state->closed = true;
    state->uv_dir = NULL;
    state->uv_child_open_pending = false;
    free(state->current_path);
    state->current_path = NULL;
    free(state->uv_dirents);
    state->uv_dirents = NULL;
    tsc_fs_dir_uv_entries_clear(state);
    tsc_fs_dir_uv_remove_pending(state);
    while (state->uv_waiters && state->uv_waiters->len > 0) {
        tsc_fs_dir_waiter_t waiter = tsc_fs_dir_uv_pop_waiter(state);
        if (!waiter.promise) continue;
        if (waiter.iterator) {
            tsc_promise_fulfill_in_place(
                waiter.promise,
                tsc_iterator_result(tsc_value_undefined(), true)
            );
        } else {
            tsc_promise_reject_in_place(waiter.promise, tsc_fs_dir_uv_error("fs.Dir is closed"));
        }
    }
    tsc_fs_dir_uv_fulfill_close_waiters(state, success);
}

static void tsc_fs_dir_uv_closedir_cb(tsc_uv_fs_t* req) {
    tsc_fs_dir_t* state = (tsc_fs_dir_t*)req;
    ssize_t result = uv_fs_get_result(req);
    uv_fs_req_cleanup(req);
    tsc_fs_dir_uv_finish_close(state, result >= 0);
}

static void tsc_fs_dir_uv_close_start(tsc_fs_dir_t* state) {
    if (!state || !state->uv_backend || state->closed || state->uv_close_started) return;
    state->uv_close_requested = true;
    if (state->uv_req_pending || state->uv_child_open_pending) return;
    if (!state->uv_dir) {
        tsc_fs_dir_uv_finish_close(state, true);
        return;
    }
    state->uv_close_started = true;
    state->uv_req_pending = true;
    tsc_fs_dir_uv_add_pending(state);
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_closedir(g_tsc_fs_uv_loop, &state->uv_req, state->uv_dir, tsc_fs_dir_uv_closedir_cb);
    if (rc < 0) {
        state->uv_req_pending = false;
        tsc_fs_dir_uv_remove_pending(state);
        uv_fs_req_cleanup(&state->uv_req);
        tsc_fs_dir_uv_finish_close(state, false);
    }
}

static void tsc_fs_dir_uv_readdir_cb(tsc_uv_fs_t* req) {
    tsc_fs_dir_t* state = (tsc_fs_dir_t*)req;
    ssize_t result = uv_fs_get_result(req);
    state->uv_req_pending = false;
    tsc_fs_dir_uv_remove_pending(state);
    if (result < 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_dir_uv_reject_waiters(state, "fs.Dir.read: could not read dir");
        if (state->uv_close_requested) tsc_fs_dir_uv_close_start(state);
        return;
    }
    if (result == 0) {
        uv_fs_req_cleanup(req);
        tsc_fs_dir_uv_entries_clear(state);
        if (!tsc_fs_dir_uv_restore_parent(state)) state->exhausted = true;
    } else {
        tsc_fs_dir_uv_fill_entries(state, (size_t)result);
        uv_fs_req_cleanup(req);
    }
    tsc_fs_dir_uv_pump(state);
}

static void tsc_fs_dir_uv_start_read(tsc_fs_dir_t* state) {
    if (!state || state->closed || state->uv_close_requested || state->uv_req_pending || !state->uv_dir) return;
    if (!tsc_fs_dir_uv_ensure_buffer(state)) {
        tsc_fs_dir_uv_reject_waiters(state, "fs.Dir.read: could not allocate dir buffer");
        return;
    }
    state->uv_dir->dirents = state->uv_dirents;
    state->uv_dir->nentries = state->uv_dirent_capacity;
    state->uv_req_pending = true;
    tsc_fs_dir_uv_add_pending(state);
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_readdir(g_tsc_fs_uv_loop, &state->uv_req, state->uv_dir, tsc_fs_dir_uv_readdir_cb);
    if (rc < 0) {
        state->uv_req_pending = false;
        tsc_fs_dir_uv_remove_pending(state);
        uv_fs_req_cleanup(&state->uv_req);
        tsc_fs_dir_uv_reject_waiters(state, "fs.Dir.read: could not read dir");
    }
}

static void tsc_fs_dir_uv_pump(tsc_fs_dir_t* state) {
    if (!state || !state->uv_backend || !state->uv_waiters) return;
    if (state->closed) {
        while (state->uv_waiters->len > 0) {
            tsc_fs_dir_waiter_t waiter = tsc_fs_dir_uv_pop_waiter(state);
            if (!waiter.promise) continue;
            if (waiter.iterator) {
                tsc_promise_fulfill_in_place(
                    waiter.promise,
                    tsc_iterator_result(tsc_value_undefined(), true)
                );
            } else {
                tsc_promise_reject_in_place(waiter.promise, tsc_fs_dir_uv_error("fs.Dir is closed"));
            }
        }
        return;
    }
    if (state->uv_close_requested) {
        while (state->uv_waiters->len > 0) {
            tsc_fs_dir_waiter_t waiter = tsc_fs_dir_uv_pop_waiter(state);
            if (!waiter.promise) continue;
            if (waiter.iterator) {
                tsc_promise_fulfill_in_place(
                    waiter.promise,
                    tsc_iterator_result(tsc_value_undefined(), true)
                );
            } else {
                tsc_promise_reject_in_place(waiter.promise, tsc_fs_dir_uv_error("fs.Dir is closed"));
            }
        }
        if (!state->uv_req_pending && !state->uv_child_open_pending) tsc_fs_dir_uv_close_start(state);
        return;
    }
    if (state->uv_child_open_pending) return;
    while (state->uv_waiters->len > 0) {
        if (tsc_fs_dir_uv_has_entries(state)) {
            tsc_fs_dir_waiter_t waiter = tsc_fs_dir_uv_pop_waiter(state);
            tsc_fs_dirent_t* dirent = NULL;
            tsc_value_t value = tsc_fs_dir_uv_take_entry(state, &dirent);
            if (state->recursive && dirent && (dirent && dirent->is_directory)) {
                tsc_fs_dir_uv_start_child(state, dirent);
            }
            if (waiter.promise) {
                tsc_promise_fulfill_in_place(
                    waiter.promise,
                    waiter.iterator ? tsc_iterator_result(value, false) : value
                );
            }
            continue;
        }
        if (state->exhausted) {
            bool close_after = false;
            while (state->uv_waiters->len > 0) {
                tsc_fs_dir_waiter_t waiter = tsc_fs_dir_uv_pop_waiter(state);
                if (!waiter.promise) continue;
                if (waiter.iterator) {
                    close_after = true;
                    tsc_promise_fulfill_in_place(
                        waiter.promise,
                        tsc_iterator_result(tsc_value_undefined(), true)
                    );
                } else {
                    tsc_promise_fulfill_in_place(waiter.promise, tsc_value_null());
                }
            }
            if (close_after) tsc_fs_dir_uv_close_start(state);
            return;
        }
        if (state->uv_child_open_pending) return;
        if (state->uv_req_pending) return;
        tsc_fs_dir_uv_start_read(state);
        return;
    }
}

static tsc_value_t tsc_fs_dir_uv_read_sync(tsc_fs_dir_t* state) {
    if (!state || state->closed || state->uv_close_requested) {
        tsc_throw_str(tsc_str_from_cstr("fs.Dir is closed"));
        return tsc_value_null();
    }
    if (state->uv_req_pending || state->uv_child_open_pending) {
        tsc_throw_str(tsc_str_from_cstr("fs.Dir has a pending operation"));
        return tsc_value_null();
    }
    if (tsc_fs_dir_uv_has_entries(state)) return tsc_fs_dir_uv_take_entry_sync(state);
    if (state->exhausted) return tsc_value_null();
    if (!tsc_fs_dir_uv_ensure_buffer(state)) {
        tsc_throw_str(tsc_str_from_cstr("fs.Dir.readSync: could not allocate dir buffer"));
        return tsc_value_null();
    }
    g_tsc_fs_uv_loop = uv_default_loop();
    for (;;) {
        state->uv_dir->dirents = state->uv_dirents;
        state->uv_dir->nentries = state->uv_dirent_capacity;
        int rc = uv_fs_readdir(g_tsc_fs_uv_loop, &state->uv_req, state->uv_dir, NULL);
        ssize_t result = rc < 0 ? (ssize_t)rc : uv_fs_get_result(&state->uv_req);
        if (result < 0) {
            uv_fs_req_cleanup(&state->uv_req);
            tsc_throw_str(tsc_str_from_cstr("fs.Dir.readSync: could not read dir"));
            return tsc_value_null();
        }
        if (result == 0) {
            uv_fs_req_cleanup(&state->uv_req);
            tsc_fs_dir_uv_entries_clear(state);
            if (tsc_fs_dir_uv_restore_parent(state)) continue;
            state->exhausted = true;
            return tsc_value_null();
        }
        tsc_fs_dir_uv_fill_entries(state, (size_t)result);
        uv_fs_req_cleanup(&state->uv_req);
        if (tsc_fs_dir_uv_has_entries(state)) return tsc_fs_dir_uv_take_entry_sync(state);
    }
}

static void tsc_fs_dir_uv_close_sync(tsc_fs_dir_t* state) {
    if (!state || state->closed) return;
    if (state->uv_req_pending || state->uv_child_open_pending) {
        tsc_throw_str(tsc_str_from_cstr("fs.Dir has a pending operation"));
        return;
    }
    state->uv_close_requested = true;
    if (!state->uv_dir) {
        tsc_fs_dir_uv_finish_close(state, true);
        return;
    }
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_closedir(g_tsc_fs_uv_loop, &state->uv_req, state->uv_dir, NULL);
    ssize_t result = rc < 0 ? (ssize_t)rc : uv_fs_get_result(&state->uv_req);
    uv_fs_req_cleanup(&state->uv_req);
    tsc_fs_dir_uv_finish_close(state, result >= 0);
    if (result < 0) tsc_throw_str(tsc_str_from_cstr("fs.Dir.closeSync: could not close dir"));
}
#endif

static bool tsc_fs_dir_fill_pending(tsc_fs_dir_t* state) {
    if (!state || !state->dir) return false;
    if (!state->pending) state->pending = tsc_fs_dir_pending_new(state->buffer_size);
    if (state->pending_index < state->pending->len) return true;
    state->pending->len = 0;
    state->pending_index = 0;

    errno = 0;
    struct dirent* entry;
    while (state->pending->len < state->buffer_size && (entry = readdir(state->dir))) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char* name = strdup(entry->d_name);
        if (!name) {
            tsc_throw_str(tsc_str_from_cstr("fs.Dir.read: could not buffer dir entry"));
            return false;
        }
        tsc_array_push_raw(state->pending, &name);
    }
    if (errno != 0) {
        tsc_throw_str(tsc_str_from_cstr("fs.Dir.read: could not read dir"));
        return false;
    }
    return state->pending->len > 0;
}

static void tsc_fs_dir_close_internal(tsc_fs_dir_t* state) {
    if (!state || state->closed) return;
#ifdef TSC_HAS_LIBUV
    if (state->uv_backend) {
        tsc_fs_dir_uv_close_sync(state);
        return;
    }
#endif
    state->closed = true;
    if (state->dir) {
        closedir(state->dir);
        state->dir = NULL;
    }
    free(state->current_path);
    state->current_path = NULL;
    tsc_fs_dir_pending_clear(state->pending, state->pending_index);
    state->pending_index = 0;
    if (state->frames) {
        for (size_t i = 0; i < state->frames->len; i++) {
            tsc_fs_dir_frame_t* frame = &TSC_ARR(tsc_fs_dir_frame_t, state->frames, i);
            if (frame->dir) closedir(frame->dir);
            free(frame->path);
            tsc_fs_dir_pending_clear(frame->pending, frame->pending_index);
            frame->pending = NULL;
            frame->pending_index = 0;
        }
        state->frames->len = 0;
    }
}

static tsc_value_t tsc_fs_dir_read_entry(tsc_fs_dir_t* state) {
    if (!state || state->closed) {
        tsc_throw_str(tsc_str_from_cstr("fs.Dir is closed"));
        return tsc_value_null();
    }
#ifdef TSC_HAS_LIBUV
    if (state->uv_backend) return tsc_fs_dir_uv_read_sync(state);
#endif
    if (state->exhausted) return tsc_value_null();
    while (state->dir) {
        if (!tsc_fs_dir_fill_pending(state)) {
            if (errno != 0) return tsc_value_null();
            closedir(state->dir);
            state->dir = NULL;
            free(state->current_path);
            state->current_path = NULL;
            tsc_fs_dir_pending_clear(state->pending, state->pending_index);
            state->pending = NULL;
            state->pending_index = 0;
            if (state->recursive && state->frames && state->frames->len > 0) {
                tsc_fs_dir_frame_t frame = TSC_ARR(tsc_fs_dir_frame_t, state->frames, state->frames->len - 1);
                state->frames->len--;
                state->dir = frame.dir;
                state->current_path = frame.path;
                state->pending = frame.pending;
                state->pending_index = frame.pending_index;
                continue;
            }
            state->exhausted = true;
            return tsc_value_null();
        }
        char* name = TSC_ARR(char*, state->pending, state->pending_index);
        state->pending_index++;
        if (state->pending_index == state->pending->len) {
            state->pending->len = 0;
            state->pending_index = 0;
        }
        const char* parent_path = state->current_path ? state->current_path : state->path->data;
        tsc_fs_dirent_t* dirent = fs_dirent_from_path(parent_path, name);
        tsc_value_t value = tsc_fs_dirent_value(dirent, state->encoding);
        if (state->recursive && dirent->is_directory) {
            char* child_path = fs_join_path(parent_path, name);
            DIR* child = opendir(child_path);
            if (child) {
                tsc_fs_dir_frame_t frame;
                frame.dir = state->dir;
                frame.path = state->current_path;
                frame.pending = state->pending;
                frame.pending_index = state->pending_index;
                tsc_array_push_raw(state->frames, &frame);
                state->dir = child;
                state->current_path = child_path;
                state->pending = tsc_fs_dir_pending_new(state->buffer_size);
                state->pending_index = 0;
            } else {
                free(child_path);
            }
        }
        free(name);
        return value;
    }
    return tsc_value_null();
}



#ifdef TSC_HAS_LIBUV
static tsc_value_t tsc_fs_dir_uv_wait(tsc_fs_dir_t* state, bool iterator) {
    tsc_promise_t* promise = tsc_promise_pending();
    if (!state || state->closed || state->uv_close_requested) {
        if (iterator) {
            tsc_promise_fulfill_in_place(
                promise,
                tsc_iterator_result(tsc_value_undefined(), true)
            );
        } else {
            tsc_promise_reject_in_place(promise, tsc_fs_dir_uv_error("fs.Dir is closed"));
        }
        return tsc_value_promise(promise);
    }
    tsc_fs_dir_waiter_t waiter;
    waiter.promise = promise;
    waiter.iterator = iterator;
    tsc_array_push_raw(state->uv_waiters, &waiter);
    tsc_fs_dir_uv_pump(state);
    return tsc_value_promise(promise);
}
#endif

static tsc_value_t tsc_fs_dir_read_sync_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    return tsc_fs_dir_read_entry((tsc_fs_dir_t*)env);
}

static tsc_value_t tsc_fs_dir_read_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_fs_dir_t* state = (tsc_fs_dir_t*)env;
#ifdef TSC_HAS_LIBUV
    if (state && state->uv_backend) return tsc_fs_dir_uv_wait(state, false);
#endif
    TSC_TRY_FRAME(frame);
    tsc_try_push(&frame);
    if (setjmp(frame.jb) == 0) {
        tsc_value_t value = tsc_fs_dir_read_entry(state);
        tsc_try_pop();
        return tsc_value_promise(tsc_promise_resolve(value));
    }
    return tsc_value_promise(tsc_promise_reject(tsc_current_error_value()));
}

static tsc_value_t tsc_fs_dir_close_sync_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_fs_dir_close_internal((tsc_fs_dir_t*)env);
    return tsc_value_undefined();
}

static tsc_value_t tsc_fs_dir_close_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
#ifdef TSC_HAS_LIBUV
    tsc_fs_dir_t* state = (tsc_fs_dir_t*)env;
    if (state && state->uv_backend) {
        tsc_promise_t* promise = tsc_promise_pending();
        if (state->closed) {
            tsc_promise_fulfill_in_place(promise, tsc_value_undefined());
        } else {
            state->uv_close_requested = true;
            tsc_array_push_raw(state->uv_close_waiters, &promise);
            tsc_fs_dir_uv_close_start(state);
            tsc_fs_dir_uv_pump(state);
        }
        return tsc_value_promise(promise);
    }
#endif
    tsc_fs_dir_close_internal((tsc_fs_dir_t*)env);
    return tsc_value_promise(tsc_promise_resolve(tsc_value_undefined()));
}

static tsc_value_t tsc_fs_dir_next_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
    (void)args;
    tsc_fs_dir_t* state = (tsc_fs_dir_t*)env;
#ifdef TSC_HAS_LIBUV
    if (state && state->uv_backend) return tsc_fs_dir_uv_wait(state, true);
#endif
    if (!state || state->closed || state->exhausted || !state->dir) {
        return tsc_value_promise(tsc_promise_resolve(
            tsc_iterator_result(tsc_value_undefined(), true)
        ));
    }
    TSC_TRY_FRAME(frame);
    tsc_try_push(&frame);
    if (setjmp(frame.jb) == 0) {
        tsc_value_t value = tsc_fs_dir_read_entry(state);
        tsc_try_pop();
        if (value == tsc_value_null()) {
            tsc_fs_dir_close_internal(state);
            return tsc_value_promise(tsc_promise_resolve(
                tsc_iterator_result(tsc_value_undefined(), true)
            ));
        }
        return tsc_value_promise(tsc_promise_resolve(
            tsc_iterator_result(value, false)
        ));
    }
    return tsc_value_promise(tsc_promise_reject(tsc_current_error_value()));
}

static tsc_value_t tsc_fs_dir_return_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    (void)this_arg;
#ifdef TSC_HAS_LIBUV
    tsc_fs_dir_t* state = (tsc_fs_dir_t*)env;
    if (state && state->uv_backend) {
        tsc_fs_dir_uv_close_start(state);
        tsc_value_t value = args && args->len > 0 ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
        return tsc_value_promise(tsc_promise_resolve(tsc_iterator_result(value, true)));
    }
#endif
    tsc_fs_dir_close_internal((tsc_fs_dir_t*)env);
    tsc_value_t value = args && args->len > 0 ? TSC_ARR(tsc_value_t, args, 0) : tsc_value_undefined();
    return tsc_value_promise(tsc_promise_resolve(tsc_iterator_result(value, true)));
}

static tsc_value_t tsc_fs_dir_async_iterator_builtin(void* env, tsc_value_t this_arg, tsc_array_t* args) {
    tsc_fs_dir_t* state = (tsc_fs_dir_t*)env;
    (void)this_arg;
    (void)args;
    return state ? state->value : tsc_value_undefined();
}

static tsc_value_t tsc_fs_dir_value(tsc_fs_dir_t* state) {
    tsc_object_t* object = tsc_object_new();
    tsc_object_define(object, tsc_str_from_lit("path", 4), tsc_value_string(state->path), false, true, false);
    tsc_object_set(object, tsc_str_from_lit("readSync", 8), tsc_value_function_builtin_named(
        tsc_fs_dir_read_sync_builtin, state, 0.0, tsc_str_from_lit("readSync", 8)
    ));
    tsc_object_set(object, tsc_str_from_lit("read", 4), tsc_value_function_builtin_named(
        tsc_fs_dir_read_builtin, state, 0.0, tsc_str_from_lit("read", 4)
    ));
    tsc_object_set(object, tsc_str_from_lit("closeSync", 9), tsc_value_function_builtin_named(
        tsc_fs_dir_close_sync_builtin, state, 0.0, tsc_str_from_lit("closeSync", 9)
    ));
    tsc_object_set(object, tsc_symbol_property_key(tsc_symbol_dispose()), tsc_value_function_builtin_named(
        tsc_fs_dir_close_sync_builtin, state, 0.0, tsc_str_from_lit("dispose", 7)
    ));
    tsc_object_set(object, tsc_str_from_lit("close", 5), tsc_value_function_builtin_named(
        tsc_fs_dir_close_builtin, state, 0.0, tsc_str_from_lit("close", 5)
    ));
    tsc_object_set(object, tsc_symbol_property_key(tsc_symbol_async_dispose()), tsc_value_function_builtin_named(
        tsc_fs_dir_close_builtin, state, 0.0, tsc_str_from_lit("asyncDispose", 12)
    ));
    tsc_object_set(object, tsc_str_from_lit("next", 4), tsc_value_function_builtin_named(
        tsc_fs_dir_next_builtin, state, 0.0, tsc_str_from_lit("next", 4)
    ));
    tsc_object_set(object, tsc_str_from_lit("return", 6), tsc_value_function_builtin_named(
        tsc_fs_dir_return_builtin, state, 1.0, tsc_str_from_lit("return", 6)
    ));
    tsc_value_t value = tsc_value_object(object);
    state->value = value;
    tsc_value_set_symbol_prop(value, tsc_symbol_async_iterator(), tsc_value_function_builtin_named(
        tsc_fs_dir_async_iterator_builtin, state, 0.0, tsc_str_from_lit("[Symbol.asyncIterator]", 22)
    ));
    return value;
}

tsc_value_t tsc_fs_opendir_sync(const tsc_str_t* path, bool recursive, const tsc_str_t* encoding, size_t buffer_size) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    DIR* dir = opendir(p);
    free(p);
    if (!dir) {
        tsc_throw_str(tsc_str_from_cstr("fs.opendirSync: could not open dir"));
        return tsc_value_undefined();
    }

    tsc_fs_dir_t* state = (tsc_fs_dir_t*)TSC_GC_MALLOC(sizeof(tsc_fs_dir_t));
    memset(state, 0, sizeof(*state));
    state->dir = dir;
    state->path = (tsc_str_t*)path;
    state->current_path = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    state->recursive = recursive;
    state->encoding = (tsc_str_t*)encoding;
    state->buffer_size = buffer_size > 0 ? buffer_size : 32;
    state->closed = false;
    state->exhausted = false;
    state->pending = tsc_fs_dir_pending_new(state->buffer_size);
    state->pending_index = 0;
    state->frames = tsc_array_new(sizeof(tsc_fs_dir_frame_t), 4);
    state->value = tsc_value_undefined();
    return tsc_fs_dir_value(state);
}

#ifdef TSC_HAS_LIBUV
static void tsc_fs_dir_open_async_remove(tsc_fs_dir_open_async_t* task) {
    tsc_fs_dir_open_async_t** cursor = &g_tsc_fs_dir_open_async;
    while (*cursor) {
        if (*cursor == task) {
            *cursor = task->next;
            task->next = NULL;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void tsc_fs_dir_open_async_abort(void* env) {
    tsc_fs_dir_open_async_t* task = (tsc_fs_dir_open_async_t*)env;
    if (!task || task->state || task->aborted) return;
    task->aborted = true;
    tsc_promise_reject_in_place(
        task->promise,
        tsc_value_get_prop(task->signal, tsc_str_from_lit("reason", 6))
    );
    if (task->req_pending) (void)uv_cancel((void*)&task->req);
}

static void tsc_fs_dir_uv_start_child(tsc_fs_dir_t* state, tsc_fs_dirent_t* dirent) {
    if (!state || !state->recursive || state->uv_child_open_pending || !dirent) return;
    const char* parent_path = state->current_path
        ? state->current_path
        : (state->path ? state->path->data : "");
    char* child_path = fs_join_path_cstr(parent_path, dirent->name->data);
    if (!child_path) return;

    tsc_fs_dir_open_async_t* task = (tsc_fs_dir_open_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_dir_open_async_t));
    memset(task, 0, sizeof(*task));
    task->state = state;
    task->path = child_path;
    task->next = g_tsc_fs_dir_open_async;
    g_tsc_fs_dir_open_async = task;
    state->uv_child_open_pending = true;
    g_tsc_fs_uv_loop = uv_default_loop();
    int rc = uv_fs_opendir(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_dir_open_async_cb);
    if (rc < 0) {
        uv_fs_req_cleanup(&task->req);
        tsc_fs_dir_open_async_remove(task);
        state->uv_child_open_pending = false;
        free(task->path);
        task->path = NULL;
        tsc_fs_dir_uv_pump(state);
    }
}

static void tsc_fs_dir_open_async_cb(tsc_uv_fs_t* req) {
    tsc_fs_dir_open_async_t* task = (tsc_fs_dir_open_async_t*)req;
    ssize_t result = uv_fs_get_result(req);
    tsc_uv_dir_t* uv_dir = (tsc_uv_dir_t*)uv_fs_get_ptr(req);
    if (task->state) {
        tsc_fs_dir_t* state = task->state;
        uv_fs_req_cleanup(req);
        tsc_fs_dir_open_async_remove(task);
        state->uv_child_open_pending = false;
        if (result >= 0 && uv_dir && !state->closed) {
            char* child_path = task->path;
            task->path = NULL;
            tsc_fs_dir_uv_push_child(state, uv_dir, child_path);
        } else {
            free(task->path);
            task->path = NULL;
        }
        if (state->uv_close_requested) tsc_fs_dir_uv_close_start(state);
        tsc_fs_dir_uv_pump(state);
        return;
    }
    task->req_pending = false;
    if (task->aborted) {
        uv_fs_req_cleanup(req);
        tsc_fs_dir_open_async_remove(task);
        free(task->path);
        task->path = NULL;
        return;
    }
    if (result < 0 || !uv_dir) {
        uv_fs_req_cleanup(req);
        tsc_promise_reject_in_place(task->promise, tsc_fs_dir_uv_error("fs.promises.opendir: could not open dir"));
        tsc_fs_dir_open_async_remove(task);
        free(task->path);
        return;
    }
    uv_fs_req_cleanup(req);

    tsc_fs_dir_t* state = (tsc_fs_dir_t*)TSC_GC_MALLOC(sizeof(tsc_fs_dir_t));
    memset(state, 0, sizeof(*state));
    state->uv_backend = true;
    state->uv_dir = uv_dir;
    state->path = tsc_str_from_cstr(task->path);
    state->current_path = strdup(task->path);
    state->recursive = task->recursive;
    state->encoding = task->encoding;
    state->buffer_size = task->buffer_size > 0 ? task->buffer_size : 32;
    state->uv_frames = tsc_array_new(sizeof(tsc_fs_dir_uv_frame_t), 4);
    state->uv_waiters = tsc_array_new(sizeof(tsc_fs_dir_waiter_t), 2);
    state->uv_close_waiters = tsc_array_new(sizeof(tsc_promise_t*), 1);
    state->value = tsc_value_undefined();
    tsc_promise_fulfill_in_place(task->promise, tsc_fs_dir_value(state));
    tsc_fs_dir_open_async_remove(task);
    free(task->path);
}

tsc_promise_t* tsc_fs_promises_opendir_async(const tsc_str_t* path, bool recursive, const tsc_str_t* encoding, size_t buffer_size, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    tsc_promise_t* promise = tsc_promise_pending();
    tsc_fs_dir_open_async_t* task = (tsc_fs_dir_open_async_t*)TSC_GC_MALLOC(sizeof(tsc_fs_dir_open_async_t));
    memset(task, 0, sizeof(*task));
    task->promise = promise;
    task->path = cstr_dup(path);
    task->encoding = (tsc_str_t*)encoding;
    task->buffer_size = buffer_size > 0 ? buffer_size : 32;
    task->recursive = recursive;
    task->signal = signal;
    task->next = g_tsc_fs_dir_open_async;
    g_tsc_fs_dir_open_async = task;
    g_tsc_fs_uv_loop = uv_default_loop();
    if (tsc_abort_signal_is_aborted(signal)) {
        tsc_fs_dir_open_async_abort(task);
        tsc_fs_dir_open_async_remove(task);
        free(task->path);
        task->path = NULL;
        return promise;
    }
    int rc = uv_fs_opendir(g_tsc_fs_uv_loop, &task->req, task->path, tsc_fs_dir_open_async_cb);
    if (rc < 0) {
        task->req_pending = false;
        uv_fs_req_cleanup(&task->req);
        tsc_promise_reject_in_place(promise, tsc_fs_dir_uv_error("fs.promises.opendir: could not open dir"));
        tsc_fs_dir_open_async_remove(task);
        free(task->path);
        task->path = NULL;
    } else {
        task->req_pending = true;
        tsc_abort_signal_add_callback(signal, tsc_fs_dir_open_async_abort, task);
    }
    return promise;
}
#else
tsc_promise_t* tsc_fs_promises_opendir_async(const tsc_str_t* path, bool recursive, const tsc_str_t* encoding, size_t buffer_size, tsc_value_t signal) {
    if (!tsc_os_text_valid(path)) return tsc_promise_reject(tsc_os_nul_error(path, "argument 'path'", TSC_OS_TEXT_PATH));
    if (tsc_abort_signal_is_aborted(signal)) {
        return tsc_promise_reject(
            tsc_value_get_prop(signal, tsc_str_from_lit("reason", 6))
        );
    }
    return tsc_promise_resolve(tsc_fs_opendir_sync(path, recursive, encoding, buffer_size));
}
#endif

void tsc_fs_access_sync(const tsc_str_t* path) {
    tsc_fs_access_sync_mode(path, (double)F_OK);
}

void tsc_fs_access_sync_mode(const tsc_str_t* path, double mode) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int m = isnan(mode) ? F_OK : (int)mode;
    int r = access(p, m);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.access: path is not accessible"));
}

void tsc_fs_chmod_sync(const tsc_str_t* path, double mode) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    mode_t m = mode < 0 ? 0 : (mode_t)mode;
    int r = chmod(p, m);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.chmodSync: could not change mode"));
}

mode_t fs_mode_from_double(double mode) {
    if (isnan(mode) || isinf(mode) || mode < 0) return 0777;
    return (mode_t)mode;
}

void tsc_fs_mkdir_sync(const tsc_str_t* path) {
    tsc_fs_mkdir_sync_opts(path, false, 0777.0);
}

void fs_mkdir_one_sync(const tsc_str_t* path, mode_t mode, const char* message) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r = mkdir(p, mode);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr(message));
}

int mkdir_recursive_cstr(const char* path, mode_t mode) {
    if (!path || path[0] == '\0') return -1;
    char* tmp = strdup(path);
    if (!tmp) return -1;
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (tmp[0] != '\0' && mkdir(tmp, mode) != 0 && errno != EEXIST) {
            int saved = errno;
            free(tmp);
            errno = saved;
            return -1;
        }
        *p = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        int saved = errno;
        free(tmp);
        errno = saved;
        return -1;
    }
    free(tmp);
    return 0;
}

void tsc_fs_mkdir_sync_opts(const tsc_str_t* path, bool recursive, double mode) {
    mode_t m = fs_mode_from_double(mode);
    if (!recursive) {
        fs_mkdir_one_sync(path, m, "fs.mkdirSync: could not create directory");
        return;
    }
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r = mkdir_recursive_cstr(p, m);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.mkdirSync: could not create directory recursively"));
}

void tsc_fs_unlink_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r = unlink(p);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.unlinkSync: could not remove file"));
}

void tsc_fs_rm_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r = remove(p);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.rmSync: could not remove path"));
}

int rm_recursive_cstr(const char* path, bool force) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return (force && errno == ENOENT) ? 0 : -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path);
    }
    DIR* d = opendir(path);
    if (!d) return -1;
    struct dirent* ent;
    while ((ent = readdir(d))) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t base_len = strlen(path);
        size_t name_len = strlen(ent->d_name);
        bool needs_slash = base_len > 0 && path[base_len - 1] != '/';
        char* child = (char*)malloc(base_len + (needs_slash ? 1 : 0) + name_len + 1);
        if (!child) {
            closedir(d);
            errno = ENOMEM;
            return -1;
        }
        memcpy(child, path, base_len);
        size_t pos = base_len;
        if (needs_slash) child[pos++] = '/';
        memcpy(child + pos, ent->d_name, name_len + 1);
        if (rm_recursive_cstr(child, force) != 0) {
            int saved = errno;
            free(child);
            closedir(d);
            errno = saved;
            return -1;
        }
        free(child);
    }
    closedir(d);
    return rmdir(path);
}

void tsc_fs_rm_sync_opts(const tsc_str_t* path, bool recursive, bool force) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r;
    if (recursive) {
        r = rm_recursive_cstr(p, force);
    } else {
        r = remove(p);
        if (r != 0 && force && errno == ENOENT) r = 0;
    }
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.rmSync: could not remove path"));
}

void tsc_fs_rmdir_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r = rmdir(p);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.rmdirSync: could not remove directory"));
}

void tsc_fs_rmdir_sync_opts(const tsc_str_t* path, bool recursive) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int r = recursive ? rm_recursive_cstr(p, false) : rmdir(p);
    free(p);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.rmdirSync: could not remove directory"));
}

char* fs_join_path_cstr(const char* base, const char* name) {
    size_t base_len = strlen(base);
    size_t name_len = strlen(name);
    bool needs_slash = base_len > 0 && base[base_len - 1] != '/';
    char* out = (char*)malloc(base_len + (needs_slash ? 1 : 0) + name_len + 1);
    if (!out) return NULL;
    memcpy(out, base, base_len);
    size_t pos = base_len;
    if (needs_slash) out[pos++] = '/';
    memcpy(out + pos, name, name_len + 1);
    return out;
}

int fs_copy_file_bytes_cstr(const char* src, const char* dest, bool force, bool error_on_exist, int copy_flags, bool preserve_timestamps) {
    struct stat src_st;
    bool have_src_stat = preserve_timestamps && stat(src, &src_st) == 0;
    if (access(dest, F_OK) == 0) {
        if (copy_flags & 1) {
            errno = EEXIST;
            return -1;
        }
        if (!force && error_on_exist) {
            errno = EEXIST;
            return -1;
        }
        if (!force) return 0;
    }
    FILE* in = fopen(src, "rb");
    if (!in) return -1;
    FILE* out = fopen(dest, "wb");
    if (!out) {
        int saved = errno;
        fclose(in);
        errno = saved;
        return -1;
    }
    char buf[8192];
    int result = 0;
    for (;;) {
        size_t n = fread(buf, 1, sizeof(buf), in);
        if (n > 0 && fwrite(buf, 1, n, out) != n) {
            result = -1;
            break;
        }
        if (n < sizeof(buf)) {
            if (ferror(in)) result = -1;
            break;
        }
    }
    int saved = errno;
    if (fclose(out) != 0 && result == 0) {
        result = -1;
        saved = errno;
    }
    fclose(in);
    if (result == 0 && have_src_stat) {
        struct timespec times[2];
#if defined(__APPLE__)
        times[0] = src_st.st_atimespec;
        times[1] = src_st.st_mtimespec;
#else
        times[0] = src_st.st_atim;
        times[1] = src_st.st_mtim;
#endif
        if (utimensat(AT_FDCWD, dest, times, 0) != 0) {
            result = -1;
            saved = errno;
        }
    }
    if (result != 0) errno = saved;
    return result;
}

char* fs_readlink_alloc_cstr(const char* path) {
    size_t cap = PATH_MAX > 0 ? (size_t)PATH_MAX : 4096;
    for (;;) {
        char* buf = (char*)malloc(cap + 1);
        if (!buf) {
            errno = ENOMEM;
            return NULL;
        }
        ssize_t n = readlink(path, buf, cap);
        if (n < 0) {
            int saved = errno;
            free(buf);
            errno = saved;
            return NULL;
        }
        if ((size_t)n < cap) {
            buf[n] = '\0';
            return buf;
        }
        free(buf);
        if (cap >= (1u << 20)) {
            errno = ENAMETOOLONG;
            return NULL;
        }
        cap *= 2;
    }
}

int fs_copy_symlink_cstr(const char* src, const char* dest, bool force, bool error_on_exist, bool verbatim_symlinks) {
    struct stat dest_st;
    if (lstat(dest, &dest_st) == 0) {
        if (!force && error_on_exist) {
            errno = EEXIST;
            return -1;
        }
        if (!force) return 0;
        if (unlink(dest) != 0) return -1;
    } else if (errno != ENOENT) {
        return -1;
    }
    char* target = verbatim_symlinks ? fs_readlink_alloc_cstr(src) : realpath(src, NULL);
    if (!target) return -1;
    int r = symlink(target, dest);
    int saved = errno;
    free(target);
    if (r != 0) errno = saved;
    return r;
}

int fs_cp_recursive_cstr(const char* src, const char* dest, bool recursive, bool force, bool error_on_exist, bool dereference, bool verbatim_symlinks, int copy_flags, bool preserve_timestamps) {
    struct stat st;
    if ((dereference ? stat(src, &st) : lstat(src, &st)) != 0) return -1;
    if (!dereference && S_ISLNK(st.st_mode)) {
        return fs_copy_symlink_cstr(src, dest, force, error_on_exist, verbatim_symlinks);
    }
    if (S_ISDIR(st.st_mode)) {
        if (!recursive) {
            errno = EISDIR;
            return -1;
        }
        struct stat dest_st;
        if (lstat(dest, &dest_st) == 0) {
            if (!S_ISDIR(dest_st.st_mode)) {
                errno = ENOTDIR;
                return -1;
            }
        } else if (errno == ENOENT) {
            if (mkdir(dest, st.st_mode & 0777) != 0) return -1;
        } else {
            return -1;
        }
        DIR* d = opendir(src);
        if (!d) return -1;
        struct dirent* ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char* child_src = fs_join_path_cstr(src, ent->d_name);
            char* child_dest = fs_join_path_cstr(dest, ent->d_name);
            if (!child_src || !child_dest) {
                free(child_src);
                free(child_dest);
                closedir(d);
                errno = ENOMEM;
                return -1;
            }
            if (fs_cp_recursive_cstr(child_src, child_dest, recursive, force, error_on_exist, dereference, verbatim_symlinks, copy_flags, preserve_timestamps) != 0) {
                int saved = errno;
                free(child_src);
                free(child_dest);
                closedir(d);
                errno = saved;
                return -1;
            }
            free(child_src);
            free(child_dest);
        }
        closedir(d);
        return 0;
    }
    if (S_ISREG(st.st_mode)) {
        return fs_copy_file_bytes_cstr(src, dest, force, error_on_exist, copy_flags, preserve_timestamps);
    }
    errno = EINVAL;
    return -1;
}

void tsc_fs_cp_sync_opts(const tsc_str_t* src, const tsc_str_t* dest, bool recursive, bool force, bool error_on_exist, bool dereference, bool verbatim_symlinks, double mode, bool preserve_timestamps) {
    char* s = tsc_os_cstr(src, "argument 'src'", TSC_OS_TEXT_PATH);
    char* d = tsc_os_cstr(dest, "argument 'dest'", TSC_OS_TEXT_PATH);
    int flags = (isnan(mode) || isinf(mode)) ? 0 : (int)mode;
    int r = fs_cp_recursive_cstr(s, d, recursive, force, error_on_exist, dereference, verbatim_symlinks, flags, preserve_timestamps);
    free(s);
    free(d);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.cpSync: could not copy path"));
}

void tsc_fs_copy_file_sync_mode(const tsc_str_t* src, const tsc_str_t* dest, double mode) {
    tsc_os_text_check(src, "argument 'src'", TSC_OS_TEXT_PATH);
    char* dest_path = tsc_os_cstr(dest, "argument 'dest'", TSC_OS_TEXT_PATH);
    int flags = (isnan(mode) || isinf(mode)) ? 0 : (int)mode;
    if ((flags & 1) && access(dest_path, F_OK) == 0) {
        free(dest_path);
        tsc_throw_str(tsc_str_from_cstr("fs.copyFileSync: destination already exists"));
    }
    free(dest_path);
    tsc_str_t* data = tsc_fs_read_file_sync(src);
    if (!data) return;
    tsc_fs_write_file_sync(dest, data);
}

void tsc_fs_copy_file_sync(const tsc_str_t* src, const tsc_str_t* dest) {
    tsc_fs_copy_file_sync_mode(src, dest, 0.0);
}

void tsc_fs_rename_sync(const tsc_str_t* old_path, const tsc_str_t* new_path) {
    char* oldp = tsc_os_cstr(old_path, "argument 'oldPath'", TSC_OS_TEXT_PATH);
    char* newp = tsc_os_cstr(new_path, "argument 'newPath'", TSC_OS_TEXT_PATH);
    int r = rename(oldp, newp);
    free(oldp);
    free(newp);
    if (r != 0) tsc_throw_str(tsc_str_from_cstr("fs.renameSync: could not rename path"));
}

tsc_array_t* tsc_fs_readdir_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    DIR* d = opendir(p);
    free(p);
    if (!d) {
        tsc_throw_str(tsc_str_from_cstr("fs.readdirSync: could not open dir"));
        return NULL;
    }
    tsc_array_t* a = tsc_array_new(sizeof(tsc_str_t*), 16);
    struct dirent* ent;
    while ((ent = readdir(d))) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        tsc_str_t* s = tsc_str_from_cstr(ent->d_name);
        tsc_array_push_raw(a, &s);
    }
    closedir(d);
    return a;
}

tsc_array_t* tsc_fs_readdir_buffer_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    DIR* d = opendir(p);
    free(p);
    if (!d) {
        tsc_throw_str(tsc_str_from_cstr("fs.readdirSync: could not open dir"));
        return NULL;
    }
    tsc_array_t* a = tsc_array_new(sizeof(tsc_buffer_t*), 16);
    struct dirent* ent;
    while ((ent = readdir(d))) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        tsc_str_t* s = tsc_str_from_cstr(ent->d_name);
        tsc_buffer_t* b = tsc_buffer_from_str(s, NULL);
        tsc_array_push_raw(a, &b);
    }
    closedir(d);
    return a;
}

void fs_readdir_recursive_into(const char* root, const char* rel, tsc_array_t* out) {
    char* dir_path = rel[0] == '\0' ? strdup(root) : fs_join_path(root, rel);
    DIR* d = opendir(dir_path);
    if (!d) {
        free(dir_path);
        tsc_throw_str(tsc_str_from_cstr("fs.readdirSync: could not open dir"));
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d))) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char* child_rel = rel[0] == '\0' ? strdup(ent->d_name) : fs_join_path(rel, ent->d_name);
        tsc_str_t* child_name = tsc_str_from_cstr(child_rel);
        tsc_array_push_raw(out, &child_name);

        char* child_path = fs_join_path(root, child_rel);
        struct stat st;
        bool descend = lstat(child_path, &st) == 0 && S_ISDIR(st.st_mode);
        free(child_path);
        if (descend) fs_readdir_recursive_into(root, child_rel, out);
        free(child_rel);
    }
    closedir(d);
    free(dir_path);
}

void fs_readdir_recursive_buffer_into(const char* root, const char* rel, tsc_array_t* out) {
    char* dir_path = rel[0] == '\0' ? strdup(root) : fs_join_path(root, rel);
    DIR* d = opendir(dir_path);
    if (!d) {
        free(dir_path);
        tsc_throw_str(tsc_str_from_cstr("fs.readdirSync: could not open dir"));
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d))) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char* child_rel = rel[0] == '\0' ? strdup(ent->d_name) : fs_join_path(rel, ent->d_name);
        tsc_str_t* child_name = tsc_str_from_cstr(child_rel);
        tsc_buffer_t* child_buf = tsc_buffer_from_str(child_name, NULL);
        tsc_array_push_raw(out, &child_buf);

        char* child_path = fs_join_path(root, child_rel);
        struct stat st;
        bool descend = lstat(child_path, &st) == 0 && S_ISDIR(st.st_mode);
        free(child_path);
        if (descend) fs_readdir_recursive_buffer_into(root, child_rel, out);
        free(child_rel);
    }
    closedir(d);
    free(dir_path);
}

void fs_readdir_recursive_dirents_into(const char* root, const char* rel, tsc_array_t* out) {
    char* dir_path = rel[0] == '\0' ? strdup(root) : fs_join_path(root, rel);
    DIR* d = opendir(dir_path);
    if (!d) {
        free(dir_path);
        tsc_throw_str(tsc_str_from_cstr("fs.readdirSync: could not open dir"));
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d))) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        tsc_fs_dirent_t* dirent = fs_dirent_from_path(dir_path, ent->d_name);
        tsc_value_t boxed=tsc_fs_dirent_value(dirent,NULL);tsc_array_push_raw(out, &boxed);

        char* child_rel = rel[0] == '\0' ? strdup(ent->d_name) : fs_join_path(rel, ent->d_name);
        char* child_path = fs_join_path(root, child_rel);
        struct stat st;
        bool descend = lstat(child_path, &st) == 0 && S_ISDIR(st.st_mode);
        free(child_path);
        if (descend) fs_readdir_recursive_dirents_into(root, child_rel, out);
        free(child_rel);
    }
    closedir(d);
    free(dir_path);
}

tsc_array_t* tsc_fs_readdir_recursive_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    DIR* d = opendir(p);
    if (!d) {
        free(p);
        tsc_throw_str(tsc_str_from_cstr("fs.readdirSync: could not open dir"));
        return NULL;
    }
    closedir(d);
    tsc_array_t* a = tsc_array_new(sizeof(tsc_str_t*), 16);
    fs_readdir_recursive_into(p, "", a);
    free(p);
    return a;
}

tsc_array_t* tsc_fs_readdir_recursive_buffer_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    DIR* d = opendir(p);
    if (!d) {
        free(p);
        tsc_throw_str(tsc_str_from_cstr("fs.readdirSync: could not open dir"));
        return NULL;
    }
    closedir(d);
    tsc_array_t* a = tsc_array_new(sizeof(tsc_buffer_t*), 16);
    fs_readdir_recursive_buffer_into(p, "", a);
    free(p);
    return a;
}

tsc_array_t* tsc_fs_readdir_recursive_dirents_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    DIR* d = opendir(p);
    if (!d) {
        free(p);
        tsc_throw_str(tsc_str_from_cstr("fs.readdirSync: could not open dir"));
        return NULL;
    }
    closedir(d);
    tsc_array_t* a = tsc_array_new(sizeof(tsc_value_t), 16);tsc_array_use_value_storage(a);
    fs_readdir_recursive_dirents_into(p, "", a);
    free(p);
    return a;
}

tsc_array_t* tsc_fs_readdir_dirents_sync(const tsc_str_t* path) {
    char* p = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    DIR* d = opendir(p);
    if (!d) {
        free(p);
        tsc_throw_str(tsc_str_from_cstr("fs.readdirSync: could not open dir"));
        return NULL;
    }
    tsc_array_t* a = tsc_array_new(sizeof(tsc_value_t), 16);tsc_array_use_value_storage(a);
    struct dirent* ent;
    while ((ent = readdir(d))) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        tsc_fs_dirent_t* dirent = fs_dirent_from_path(p, ent->d_name);
        tsc_value_t boxed=tsc_fs_dirent_value(dirent,NULL);tsc_array_push_raw(a, &boxed);
    }
    closedir(d);
    free(p);
    return a;
}

tsc_array_t* tsc_fs_readdir_encode_names(tsc_array_t* entries, const tsc_str_t* encoding) {
    if (!entries || !encoding) return entries;
    for (size_t i = 0; i < entries->len; i++) {
        tsc_str_t* name = TSC_ARR(tsc_str_t*, entries, i);
        if (!name) continue;
        TSC_ARR(tsc_str_t*, entries, i) = tsc_buffer_to_string(tsc_buffer_from_str(name, NULL), encoding);
    }
    return entries;
}

tsc_array_t* tsc_fs_dirents_encode_names(tsc_array_t* entries, const tsc_str_t* encoding) {
    if(!entries||!encoding)return entries;
    for(size_t i=0;i<entries->len;++i) {
        tsc_value_t entry=TSC_ARR(tsc_value_t,entries,i);void* volatile entry_root=tsc_value_gc_root(entry);
        tsc_value_t name=tsc_value_get_prop(entry,tsc_str_from_lit("name",4));void* volatile name_root=tsc_value_gc_root(name);
        tsc_buffer_t* buffer=tsc_buffer_from_str(tsc_value_to_string(name),NULL);
        tsc_value_t encoded=str_lit_eq(encoding,"buffer")?tsc_value_buffer(buffer):tsc_value_string(tsc_buffer_to_string(buffer,encoding));
        (void)tsc_value_set_prop(entry,tsc_str_from_lit("name",4),encoded);(void)entry_root;(void)name_root;
    }
    return entries;
}

/* ---------------- path ---------------- */

typedef struct {
    const tsc_str_t* source;
    size_t start, length;
    bool parent;
} path_component_t;
typedef struct {
    tsc_array_t* components;
    bool absolute, trailing;
} path_record_t;

static path_record_t path_record_new(void) {
    return (path_record_t){tsc_array_new(sizeof(path_component_t), 0), false, false};
}

/* Every POSIX path consumer uses this component stack. A parent removes one
 * ordinary component, remains relative at the boundary, or stops at root. */
static void path_record_append(path_record_t* record, const tsc_str_t* source, bool reset_absolute) {
    if (!source || source->len == 0) return;
    const bool absolute = source->data[0] == '/';
    if (reset_absolute && absolute) {
        record->components->len = 0;
        record->absolute = true;
    } else if (record->components->len == 0 && !record->absolute && absolute) {
        record->absolute = true;
    }
    record->trailing = source->data[source->len - 1] == '/';
    for (size_t cursor = 0; cursor < source->len;) {
        while (cursor < source->len && source->data[cursor] == '/') cursor++;
        const size_t start = cursor;
        while (cursor < source->len && source->data[cursor] != '/') cursor++;
        const size_t length = cursor - start;
        if (!length || (length == 1 && source->data[start] == '.')) continue;
        const bool parent = length == 2 && source->data[start] == '.' && source->data[start + 1] == '.';
        if (parent && record->components->len && !TSC_ARR(path_component_t, record->components, record->components->len - 1).parent) {
            record->components->len--;
        } else if (!parent || !record->absolute) {
            const path_component_t component = {source, start, length, parent};
            tsc_array_push_raw(record->components, &component);
        }
    }
}

static size_t path_size_add(size_t left, size_t right) {
    if (left > SIZE_MAX - right) tsc_throw_error(TSC_ERROR_RANGE, tsc_str_from_cstr("Path exceeds native String storage"));
    return left + right;
}

static tsc_str_t* path_record_render(const path_record_t* record, bool preserve_trailing) {
    const size_t count = record->components->len;
    size_t length = record->absolute ? 1 : 0;
    for (size_t index = 0; index < count; index++) {
        if (index) length = path_size_add(length, 1);
        length = path_size_add(length, TSC_ARR(path_component_t, record->components, index).length);
    }
    if (!length) length = 1;
    const bool trailing = preserve_trailing && record->trailing && !(record->absolute && count == 0);
    if (trailing) length = path_size_add(length, 1);
    tsc_str_t* result = str_alloc(length);
    size_t cursor = 0;
    if (record->absolute) ((char*)result->data)[cursor++] = '/';
    for (size_t index = 0; index < count; index++) {
        const path_component_t component = TSC_ARR(path_component_t, record->components, index);
        if (index) ((char*)result->data)[cursor++] = '/';
        memcpy((char*)result->data + cursor, component.source->data + component.start, component.length);
        cursor += component.length;
    }
    if (!cursor) ((char*)result->data)[cursor++] = '.';
    if (trailing) ((char*)result->data)[cursor++] = '/';
    return result;
}

static tsc_str_t* path_current_directory(void) {
    size_t capacity = 128;
    char* bytes = malloc(capacity);
    if (!bytes) tsc_panic("Path allocation failed");
    for (;;) {
        if (getcwd(bytes, capacity)) {
            tsc_str_t* result = tsc_str_from_cstr(bytes);
            free(bytes);
            return result;
        }
        if (errno != ERANGE) { free(bytes); tsc_throw_error(TSC_ERROR_ERROR, tsc_str_from_cstr("Cannot read current directory")); }
        capacity = path_size_add(capacity, capacity);
        char* resized = realloc(bytes, capacity);
        if (!resized) { free(bytes); tsc_panic("Path allocation failed"); }
        bytes = resized;
    }
}

static tsc_str_t* path_join_list(tsc_array_t* arguments, bool resolve) {
    path_record_t record = path_record_new();
    size_t first = 0;
    if (resolve) {
        bool absolute = false;
        for (size_t index = arguments->len; index > 0; index--) {
            const tsc_str_t* source = TSC_ARR(tsc_str_t*, arguments, index - 1);
            if (source && source->len && source->data[0] == '/') { first = index - 1; absolute = true; break; }
        }
        if (!absolute) path_record_append(&record, path_current_directory(), true);
    }
    bool started = resolve;
    for (size_t index = first; index < arguments->len; index++) {
        const tsc_str_t* source = TSC_ARR(tsc_str_t*, arguments, index);
        if (!source || !source->len) continue;
        const bool absolute = source->data[0] == '/';
        if (!resolve && started && absolute) {
            size_t start = 0;
            while (start < source->len && source->data[start] == '/') start++;
            const tsc_str_t* fragment = tsc_str_from_lit(source->data + start, source->len - start);
            path_record_append(&record, fragment, false);
            record.trailing = source->data[source->len - 1] == '/';
        } else path_record_append(&record, source, resolve);
        started = true;
    }
    return path_record_render(&record, !resolve);
}

static tsc_str_t* path_join_impl(size_t count, va_list arguments, bool resolve) {
    tsc_array_t* sources = tsc_array_new(sizeof(tsc_str_t*), 0);
    for (size_t index = 0; index < count; index++) { tsc_str_t* source = va_arg(arguments, tsc_str_t*); tsc_array_push_raw(sources, &source); }
    return path_join_list(sources, resolve);
}

tsc_str_t* tsc_path_join(size_t n, ...) {
    va_list arguments; va_start(arguments, n);
    tsc_str_t* result = path_join_impl(n, arguments, false);
    va_end(arguments);
    return result;
}

tsc_str_t* tsc_path_resolve(size_t n, ...) {
    va_list arguments; va_start(arguments, n);
    tsc_str_t* result = path_join_impl(n, arguments, true);
    va_end(arguments);
    return result;
}

bool tsc_path_is_absolute(const tsc_str_t* source) {
    return source && source->len > 0 && source->data[0] == '/';
}

tsc_str_t* tsc_path_normalize(const tsc_str_t* source) {
    path_record_t record = path_record_new();
    path_record_append(&record, source, false);
    return path_record_render(&record, true);
}

tsc_str_t* tsc_path_relative(const tsc_str_t* from, const tsc_str_t* to) {
    const tsc_str_t* cwd = path_current_directory();
    path_record_t source = path_record_new(), target = path_record_new();
    path_record_append(&source, cwd, true); path_record_append(&source, from, true);
    path_record_append(&target, cwd, true); path_record_append(&target, to, true);
    size_t common = 0;
    while (common < source.components->len && common < target.components->len) {
        const path_component_t left = TSC_ARR(path_component_t, source.components, common), right = TSC_ARR(path_component_t, target.components, common);
        if (left.length != right.length || memcmp(left.source->data + left.start, right.source->data + right.start, left.length)) break;
        common++;
    }
    path_record_t result = path_record_new();
    const tsc_str_t* parent = tsc_str_from_lit("..", 2);
    for (size_t index = common; index < source.components->len; index++) {
        const path_component_t component = {parent, 0, 2, true};
        tsc_array_push_raw(result.components, &component);
    }
    for (size_t index = common; index < target.components->len; index++) {
        const path_component_t component = TSC_ARR(path_component_t, target.components, index);
        tsc_array_push_raw(result.components, &component);
    }
    return result.components->len ? path_record_render(&result, false) : tsc_str_from_lit("", 0);
}

enum path_posix_operation {
#define TSC_PATH_POSIX(operation, name, required) PATH_POSIX_##operation,
TSC_PATH_POSIX_OPERATIONS(TSC_PATH_POSIX)
#undef TSC_PATH_POSIX
};
static const struct { const char* name; int required; } path_posix_operations[] = {
#define TSC_PATH_POSIX(operation, name, required) {#name, required},
TSC_PATH_POSIX_OPERATIONS(TSC_PATH_POSIX)
#undef TSC_PATH_POSIX
};
tsc_str_t* tsc_path_posix_values(size_t operation, tsc_array_t* arguments) {
    if (operation >= sizeof(path_posix_operations) / sizeof(*path_posix_operations))
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("Unknown POSIX path operation"));
    tsc_array_t* volatile actuals = arguments;
    const int required = path_posix_operations[operation].required;
    const size_t count = required < 0 ? actuals->len : (size_t)required;
    tsc_array_t* strings = tsc_array_new(sizeof(tsc_str_t*), 0);
    size_t first = 0;
    // Node resolve examines actual values from the right and stops at the
    // absolute boundary. Earlier arguments are evaluated but not validated.
    if (operation == PATH_POSIX_RESOLVE) for (size_t position = count; position > 0; position--) {
        const tsc_value_t value = tsc_value_get_prop(tsc_value_array(actuals), tsc_str_from_num((double)(position - 1)));
        if (!tsc_str_eq(tsc_value_typeof(value), tsc_str_from_cstr("string")))
            tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("Path argument must be a String"));
        const tsc_str_t* source = tsc_value_as_string(value);
        if (source->len && source->data[0] == '/') { first = position - 1; break; }
    }
    for (size_t index = first; index < count; index++) {
        const tsc_value_t value = index < actuals->len ? tsc_value_get_prop(tsc_value_array(actuals), tsc_str_from_num((double)index)) : tsc_value_undefined();
        if (!tsc_str_eq(tsc_value_typeof(value), tsc_str_from_cstr("string")))
            tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("Path argument must be a String"));
        tsc_str_t* source = tsc_value_as_string(value); tsc_array_push_raw(strings, &source);
    }
    if (operation == PATH_POSIX_JOIN || operation == PATH_POSIX_RESOLVE) return path_join_list(strings, operation == PATH_POSIX_RESOLVE);
    if (operation == PATH_POSIX_NORMALIZE) return tsc_path_normalize(TSC_ARR(tsc_str_t*, strings, 0));
    return tsc_path_relative(TSC_ARR(tsc_str_t*, strings, 0), TSC_ARR(tsc_str_t*, strings, 1));
}

static bool glob_match_inner(const char* path, size_t path_len, const char* pattern, size_t pattern_len) {
    size_t i = 0, j = 0;
    while (i < path_len && j < pattern_len) {
        if (pattern[j] == '*') {
            while (j < pattern_len && pattern[j] == '*') {
                j++;
            }
            if (j == pattern_len) {
                for (size_t k = i; k < path_len; k++) {
                    if (path[k] == '/') return false;
                }
                return true;
            }
            for (size_t k = i; k <= path_len; k++) {
                if (k > i && path[k - 1] == '/') {
                    break;
                }
                if (glob_match_inner(path + k, path_len - k, pattern + j, pattern_len - j)) {
                    return true;
                }
            }
            return false;
        } else if (pattern[j] == '?') {
            if (path[i] == '/') {
                return false;
            }
            i++;
            j++;
        } else {
            if (path[i] != pattern[j]) {
                return false;
            }
            i++;
            j++;
        }
    }
    if (i == path_len && j == pattern_len) {
        return true;
    }
    while (j < pattern_len && pattern[j] == '*') {
        j++;
    }
    return i == path_len && j == pattern_len;
}

bool tsc_path_matches_glob(const tsc_str_t* path, const tsc_str_t* pattern) {
    if (!path || !pattern) return false;
    return glob_match_inner(path->data, path->len, pattern->data, pattern->len);
}

tsc_str_t* tsc_path_basename(const tsc_str_t* p) {
    if (p->len == 0) return tsc_str_from_lit("", 0);
    size_t end = p->len;
    while (end > 0 && p->data[end - 1] == '/') end--;
    size_t start = end;
    while (start > 0 && p->data[start - 1] != '/') start--;
    tsc_str_t* r = str_alloc(end - start);
    memcpy((char*)r->data, p->data + start, end - start);
    return r;
}

tsc_str_t* tsc_path_basename_suffix(const tsc_str_t* p, const tsc_str_t* suffix) {
    tsc_str_t* base = tsc_path_basename(p);
    if (!suffix || suffix->len == 0 || suffix->len > base->len) return base;
    size_t start = base->len - suffix->len;
    if (memcmp(base->data + start, suffix->data, suffix->len) != 0) return base;
    tsc_str_t* r = str_alloc(start);
    memcpy((char*)r->data, base->data, start);
    return r;
}

tsc_str_t* tsc_path_dirname(const tsc_str_t* p) {
    if (p->len == 0) return tsc_str_from_lit(".", 1);
    size_t end = p->len;
    while (end > 1 && p->data[end - 1] == '/') end--;
    size_t slash = end;
    while (slash > 0 && p->data[slash - 1] != '/') slash--;
    if (slash == 0) return tsc_str_from_lit(".", 1);
    while (slash > 1 && p->data[slash - 1] == '/') slash--;
    tsc_str_t* r = str_alloc(slash);
    memcpy((char*)r->data, p->data, slash);
    return r;
}

static bool is_slash(char c) {
    return c == '/' || c == '\\';
}

static bool is_drive_letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static size_t get_win32_root_len(const char* data, size_t len) {
    if (len == 0) return 0;
    if (len >= 2 && is_slash(data[0]) && is_slash(data[1])) {
        size_t i = 2;
        while (i < len && !is_slash(data[i])) i++;
        if (i < len) {
            i++;
            while (i < len && !is_slash(data[i])) i++;
            if (i < len) {
                return i + 1;
            }
            return i;
        }
        return len;
    }
    if (len >= 2 && data[1] == ':' && is_drive_letter(data[0])) {
        if (len >= 3 && is_slash(data[2])) {
            return 3;
        }
        return 2;
    }
    if (is_slash(data[0])) {
        return 1;
    }
    return 0;
}

bool tsc_path_win32_is_absolute(const tsc_str_t* p) {
    if (!p || p->len == 0) return false;
    if (is_slash(p->data[0])) return true;
    if (p->len >= 2 && p->data[1] == ':' && is_drive_letter(p->data[0])) {
        if (p->len == 2 || is_slash(p->data[2])) return true;
    }
    return false;
}

tsc_str_t* tsc_path_win32_normalize(const tsc_str_t* p) {
    if (!p || p->len == 0) return tsc_str_from_lit(".", 1);
    size_t root_len = get_win32_root_len((const char*)p->data, p->len);

    char buf[4096];
    size_t pos = 0;

    for (size_t i = 0; i < root_len; i++) {
        buf[pos++] = is_slash(p->data[i]) ? '\\' : p->data[i];
    }

    bool root_is_abs = (root_len > 0 && buf[root_len - 1] == '\\');

    size_t starts[256];
    size_t lens[256];
    bool parents[256];
    size_t top = 0;

    bool trailing_slash = p->len > 0 && is_slash(p->data[p->len - 1]);
    bool last_normal = false;

    for (size_t i = root_len; i <= p->len;) {
        while (i < p->len && is_slash(p->data[i])) i++;
        size_t start = i;
        while (i < p->len && !is_slash(p->data[i])) i++;
        size_t len = i - start;
        if (len == 0) break;
        if (len == 1 && p->data[start] == '.') {
            last_normal = false;
            continue;
        }
        if (len == 2 && p->data[start] == '.' && p->data[start + 1] == '.') {
            if (top > 0 && !parents[top - 1]) {
                top--;
            } else if (!root_is_abs) {
                starts[top] = top > 0 ? starts[top - 1] + lens[top - 1] + 1 : 0;
                lens[top] = 2;
                parents[top] = true;
                top++;
            }
            last_normal = false;
            continue;
        }
        if (top >= 256) break;
        starts[top] = start;
        lens[top] = len;
        parents[top] = false;
        top++;
        last_normal = true;
    }

    for (size_t i = 0; i < top; i++) {
        if (pos > root_len) {
            if (pos + 1 >= sizeof buf) break;
            buf[pos++] = '\\';
        }
        if (pos + lens[i] >= sizeof buf) break;
        memcpy(buf + pos, p->data + starts[i], lens[i]);
        pos += lens[i];
    }

    if (pos == 0) {
        buf[pos++] = '.';
    }
    if (trailing_slash && last_normal && !(root_is_abs && pos == root_len)) {
        if (pos + 1 < sizeof buf && buf[pos - 1] != '\\') {
            buf[pos++] = '\\';
        }
    }
    tsc_str_t* r = str_alloc(pos);
    memcpy((char*)r->data, buf, pos);
    return r;
}

static tsc_str_t* path_win32_join_impl(size_t n, va_list ap, bool resolve) {
    char buf[8192];
    size_t pos = 0;
    if (resolve) {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof cwd)) {
            size_t l = strlen(cwd);
            if (l < sizeof buf) {
                for (size_t i = 0; i < l; i++) {
                    buf[pos++] = is_slash(cwd[i]) ? '\\' : cwd[i];
                }
            }
        }
    }
    for (size_t i = 0; i < n; i++) {
        tsc_str_t* s = va_arg(ap, tsc_str_t*);
        if (!s || s->len == 0) continue;

        bool s_abs = tsc_path_win32_is_absolute(s);
        if (resolve && s_abs) {
            pos = 0;
        }

        if (pos > 0 && buf[pos - 1] != '\\' && (!s_abs || !resolve)) {
            if (pos + 1 >= sizeof buf) break;
            buf[pos++] = '\\';
        }

        for (size_t j = 0; j < s->len; j++) {
            if (pos >= sizeof buf - 1) break;
            buf[pos++] = is_slash(s->data[j]) ? '\\' : s->data[j];
        }
    }

    tsc_str_t* temp = str_alloc(pos);
    memcpy((char*)temp->data, buf, pos);
    return tsc_path_win32_normalize(temp);
}

tsc_str_t* tsc_path_win32_join(size_t n, ...) {
    va_list ap; va_start(ap, n);
    tsc_str_t* r = path_win32_join_impl(n, ap, false);
    va_end(ap);
    return r;
}

tsc_str_t* tsc_path_win32_resolve(size_t n, ...) {
    va_list ap; va_start(ap, n);
    tsc_str_t* r = path_win32_join_impl(n, ap, true);
    va_end(ap);
    return r;
}

tsc_str_t* tsc_path_win32_basename(const tsc_str_t* p) {
    if (!p || p->len == 0) return tsc_str_from_lit("", 0);
    size_t root_len = get_win32_root_len((const char*)p->data, p->len);
    if (p->len == root_len) {
        if (root_len > 0 && p->data[root_len - 1] != ':' && p->data[root_len - 1] != '/' && p->data[root_len - 1] != '\\') {
            if (p->len >= 2 && is_slash(p->data[0]) && is_slash(p->data[1])) {
                return tsc_str_from_lit("", 0);
            }
        }
        if (root_len >= 2 && p->data[1] == ':' && is_drive_letter(p->data[0])) {
            if (root_len == 2) {
                tsc_str_t* r = str_alloc(2);
                memcpy((char*)r->data, p->data, 2);
                return r;
            }
        }
        return tsc_str_from_lit("", 0);
    }
    size_t end = p->len;
    while (end > root_len && is_slash(p->data[end - 1])) end--;
    size_t start = end;
    while (start > root_len && !is_slash(p->data[start - 1])) start--;
    tsc_str_t* r = str_alloc(end - start);
    memcpy((char*)r->data, p->data + start, end - start);
    return r;
}

tsc_str_t* tsc_path_win32_basename_suffix(const tsc_str_t* p, const tsc_str_t* suffix) {
    tsc_str_t* base = tsc_path_win32_basename(p);
    if (!suffix || suffix->len == 0 || suffix->len > base->len) return base;
    size_t start = base->len - suffix->len;
    if (memcmp(base->data + start, suffix->data, suffix->len) != 0) return base;
    tsc_str_t* r = str_alloc(start);
    memcpy((char*)r->data, base->data, start);
    return r;
}

tsc_str_t* tsc_path_win32_dirname(const tsc_str_t* p) {
    if (!p || p->len == 0) return tsc_str_from_lit(".", 1);
    size_t root_len = get_win32_root_len((const char*)p->data, p->len);
    if (p->len <= root_len) {
        tsc_str_t* r = str_alloc(p->len);
        memcpy((char*)r->data, p->data, p->len);
        return r;
    }
    size_t end = p->len;
    while (end > root_len && is_slash(p->data[end - 1])) end--;
    size_t slash = end;
    while (slash > root_len && !is_slash(p->data[slash - 1])) slash--;
    if (slash == root_len) {
        if (root_len > 0) {
            tsc_str_t* r = str_alloc(root_len);
            memcpy((char*)r->data, p->data, root_len);
            return r;
        }
        return tsc_str_from_lit(".", 1);
    }
    size_t dir_end = slash - 1;
    while (dir_end > root_len && is_slash(p->data[dir_end - 1])) dir_end--;
    tsc_str_t* r = str_alloc(dir_end);
    memcpy((char*)r->data, p->data, dir_end);
    return r;
}

tsc_str_t* tsc_path_win32_extname(const tsc_str_t* p) {
    if (!p || p->len == 0) return tsc_str_from_lit("", 0);
    for (size_t i = p->len; i > 0; i--) {
        char c = p->data[i - 1];
        if (is_slash(c) || c == ':') break;
        if (c == '.') {
            if (i == 1 || is_slash(p->data[i - 2]) || p->data[i - 2] == ':') return tsc_str_from_lit("", 0);
            tsc_str_t* r = str_alloc(p->len - (i - 1));
            memcpy((char*)r->data, p->data + (i - 1), p->len - (i - 1));
            return r;
        }
    }
    return tsc_str_from_lit("", 0);
}

tsc_value_t tsc_path_win32_parse(const tsc_str_t* p) {
    tsc_object_t* out = tsc_object_new();
    if (!p) p = tsc_str_from_lit("", 0);
    size_t root_len = get_win32_root_len((const char*)p->data, p->len);
    tsc_str_t* root = path_str_slice(p, 0, root_len);
    for (size_t i = 0; i < root->len; i++) {
        if (is_slash(root->data[i])) ((char*)root->data)[i] = '\\';
    }
    tsc_str_t* dir = tsc_path_win32_dirname(p);
    if (str_lit_eq(dir, ".") && !tsc_path_win32_is_absolute(p)) dir = tsc_str_from_lit("", 0);
    for (size_t i = 0; i < dir->len; i++) {
        if (is_slash(dir->data[i])) ((char*)dir->data)[i] = '\\';
    }
    tsc_str_t* base = tsc_path_win32_basename(p);
    tsc_str_t* ext = tsc_path_win32_extname(base);
    size_t name_len = base->len >= ext->len ? base->len - ext->len : base->len;
    tsc_str_t* name = path_str_slice(base, 0, name_len);
    tsc_object_set(out, tsc_str_from_lit("root", 4), tsc_value_string(root));
    tsc_object_set(out, tsc_str_from_lit("dir", 3), tsc_value_string(dir));
    tsc_object_set(out, tsc_str_from_lit("base", 4), tsc_value_string(base));
    tsc_object_set(out, tsc_str_from_lit("ext", 3), tsc_value_string(ext));
    tsc_object_set(out, tsc_str_from_lit("name", 4), tsc_value_string(name));
    return tsc_value_object(out);
}

tsc_str_t* tsc_path_win32_format(tsc_value_t path_object) {
    tsc_str_t* root = path_get_string_prop(path_object, "root", 4);
    tsc_str_t* dir = path_get_string_prop(path_object, "dir", 3);
    tsc_str_t* base = path_get_string_prop(path_object, "base", 4);
    if (!base) {
        tsc_str_t* name = path_get_string_prop(path_object, "name", 4);
        tsc_str_t* ext = path_get_string_prop(path_object, "ext", 3);
        if (!name) name = tsc_str_from_lit("", 0);
        if (!ext) ext = tsc_str_from_lit("", 0);
        base = tsc_str_concat(name, ext);
    }
    if (!root) root = tsc_str_from_lit("", 0);
    if (!dir) dir = tsc_str_from_lit("", 0);
    if (dir->len > 0) {
        if (base->len == 0) return dir;
        if (dir->data[dir->len - 1] == '\\' || dir->data[dir->len - 1] == '/') return tsc_str_concat(dir, base);
        return tsc_str_concat_n(3, dir, tsc_str_from_lit("\\", 1), base);
    }
    if (root->len > 0) {
        if (base->len == 0) return root;
        if (root->data[root->len - 1] == '\\' || root->data[root->len - 1] == '/') return tsc_str_concat(root, base);
        return tsc_str_concat_n(3, root, tsc_str_from_lit("\\", 1), base);
    }
    return base;
}

static bool path_win32_eq_ci(const char* a, size_t a_len, const char* b, size_t b_len) {
    if (a_len != b_len) return false;
    for (size_t i = 0; i < a_len; i++) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = ca - 'A' + 'a';
        if (cb >= 'A' && cb <= 'Z') cb = cb - 'A' + 'a';
        if (ca == '/') ca = '\\';
        if (cb == '/') cb = '\\';
        if (ca != cb) return false;
    }
    return true;
}

static size_t path_win32_split_components_after(const tsc_str_t* p, size_t offset, size_t starts[256], size_t lens[256]) {
    size_t count = 0;
    for (size_t i = offset; i < p->len && count < 256;) {
        while (i < p->len && (p->data[i] == '/' || p->data[i] == '\\')) i++;
        size_t start = i;
        while (i < p->len && !(p->data[i] == '/' || p->data[i] == '\\')) i++;
        size_t len = i - start;
        if (len == 0) break;
        if (len == 1 && p->data[start] == '.') continue;
        starts[count] = start;
        lens[count] = len;
        count++;
    }
    return count;
}

tsc_str_t* tsc_path_win32_relative(const tsc_str_t* from, const tsc_str_t* to) {
    tsc_str_t* from_norm = tsc_path_win32_normalize(from);
    tsc_str_t* to_norm = tsc_path_win32_normalize(to);
    if (path_win32_eq_ci((const char*)from_norm->data, from_norm->len, (const char*)to_norm->data, to_norm->len)) {
        return tsc_str_from_lit("", 0);
    }
    size_t from_root_len = get_win32_root_len((const char*)from_norm->data, from_norm->len);
    size_t to_root_len = get_win32_root_len((const char*)to_norm->data, to_norm->len);
    if (!path_win32_eq_ci((const char*)from_norm->data, from_root_len, (const char*)to_norm->data, to_root_len)) {
        return to_norm;
    }

    size_t from_starts[256], from_lens[256], to_starts[256], to_lens[256];
    size_t from_count = path_win32_split_components_after(from_norm, from_root_len, from_starts, from_lens);
    size_t to_count = path_win32_split_components_after(to_norm, to_root_len, to_starts, to_lens);
    size_t common = 0;
    while (
        common < from_count &&
        common < to_count &&
        from_lens[common] == to_lens[common] &&
        path_win32_eq_ci((const char*)(from_norm->data + from_starts[common]), from_lens[common], (const char*)(to_norm->data + to_starts[common]), to_lens[common])
    ) {
        common++;
    }

    char buf[4096];
    size_t pos = 0;
    for (size_t i = common; i < from_count; i++) {
        if (pos > 0) {
            if (pos + 1 >= sizeof buf) break;
            buf[pos++] = '\\';
        }
        if (pos + 2 >= sizeof buf) break;
        memcpy(buf + pos, "..", 2);
        pos += 2;
    }
    for (size_t i = common; i < to_count; i++) {
        if (pos > 0) {
            if (pos + 1 >= sizeof buf) break;
            buf[pos++] = '\\';
        }
        if (pos + to_lens[i] >= sizeof buf) break;
        memcpy(buf + pos, to_norm->data + to_starts[i], to_lens[i]);
        pos += to_lens[i];
    }
    tsc_str_t* r = str_alloc(pos);
    memcpy((char*)r->data, buf, pos);
    return r;
}

static bool glob_win32_match_inner(const char* path, size_t path_len, const char* pattern, size_t pattern_len) {
    size_t i = 0, j = 0;
    while (i < path_len && j < pattern_len) {
        if (pattern[j] == '*') {
            while (j < pattern_len && pattern[j] == '*') {
                j++;
            }
            if (j == pattern_len) {
                for (size_t k = i; k < path_len; k++) {
                    if (path[k] == '/' || path[k] == '\\') return false;
                }
                return true;
            }
            for (size_t k = i; k <= path_len; k++) {
                if (k > i && (path[k - 1] == '/' || path[k - 1] == '\\')) {
                    break;
                }
                if (glob_win32_match_inner(path + k, path_len - k, pattern + j, pattern_len - j)) {
                    return true;
                }
            }
            return false;
        } else if (pattern[j] == '?') {
            if (path[i] == '/' || path[i] == '\\') {
                return false;
            }
            i++;
            j++;
        } else {
            char cp = path[i];
            char cpat = pattern[j];
            if (cp >= 'A' && cp <= 'Z') cp = cp - 'A' + 'a';
            if (cpat >= 'A' && cpat <= 'Z') cpat = cpat - 'A' + 'a';
            if (cp == '/') cp = '\\';
            if (cpat == '/') cpat = '\\';
            if (cp != cpat) {
                return false;
            }
            i++;
            j++;
        }
    }
    if (i == path_len && j == pattern_len) {
        return true;
    }
    while (j < pattern_len && pattern[j] == '*') {
        j++;
    }
    return i == path_len && j == pattern_len;
}

bool tsc_path_win32_matches_glob(const tsc_str_t* path, const tsc_str_t* pattern) {
    if (!path || !pattern) return false;
    return glob_win32_match_inner(path->data, path->len, pattern->data, pattern->len);
}

/* ---------------- os ---------------- */

tsc_str_t* tsc_os_platform(void) {
#if defined(__linux__)
    return tsc_str_from_lit("linux", 5);
#elif defined(__APPLE__)
    return tsc_str_from_lit("darwin", 6);
#elif defined(_WIN32)
    return tsc_str_from_lit("win32", 5);
#else
    return tsc_str_from_lit("unknown", 7);
#endif
}

tsc_str_t* tsc_os_type(void) {
#if defined(__linux__)
    return tsc_str_from_lit("Linux", 5);
#elif defined(__APPLE__)
    return tsc_str_from_lit("Darwin", 6);
#elif defined(_WIN32)
    return tsc_str_from_lit("Windows_NT", 10);
#else
    return tsc_str_from_lit("Unknown", 7);
#endif
}

tsc_str_t* tsc_os_release(void) {
    struct utsname u;
    if (uname(&u) == 0) {
        return tsc_str_from_cstr(u.release);
    }
    return tsc_str_from_lit("unknown", 7);
}

tsc_str_t* tsc_os_version(void) {
    struct utsname u;
    if (uname(&u) == 0) {
        return tsc_str_from_cstr(u.version);
    }
    return tsc_str_from_lit("unknown", 7);
}

tsc_str_t* tsc_os_endianness(void) {
    uint16_t value = 1;
    return (*(uint8_t*)&value) == 1 ? tsc_str_from_lit("LE", 2) : tsc_str_from_lit("BE", 2);
}

tsc_str_t* tsc_os_machine(void) {
    struct utsname u;
    if (uname(&u) == 0) {
        return tsc_str_from_cstr(u.machine);
    }
    return tsc_os_arch();
}

tsc_str_t* tsc_os_arch(void) {
#if defined(__x86_64__) || defined(_M_X64)
    return tsc_str_from_lit("x64", 3);
#elif defined(__aarch64__) || defined(_M_ARM64)
    return tsc_str_from_lit("arm64", 5);
#elif defined(__i386__) || defined(_M_IX86)
    return tsc_str_from_lit("ia32", 4);
#elif defined(__arm__)
    return tsc_str_from_lit("arm", 3);
#else
    return tsc_str_from_lit("unknown", 7);
#endif
}

tsc_str_t* tsc_os_hostname(void) {
    char buf[256];
    if (gethostname(buf, sizeof buf) == 0) {
        buf[sizeof buf - 1] = '\0';
        return tsc_str_from_cstr(buf);
    }
    return tsc_str_from_lit("unknown", 7);
}

tsc_str_t* tsc_os_tmpdir(void) {
    const char* t = getenv("TMPDIR");
    if (!t) t = "/tmp";
    return tsc_str_from_cstr(t);
}

tsc_str_t* tsc_os_homedir(void) {
    const char* h = getenv("HOME");
    if (!h) h = "/";
    return tsc_str_from_cstr(h);
}

double tsc_os_cpu_count(void) {
#if defined(_SC_NPROCESSORS_ONLN)
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0) return (double)n;
#endif
    return 1.0;
}

double tsc_os_available_parallelism(void) {
    return tsc_os_cpu_count();
}

double tsc_os_totalmem(void) {
#if defined(__linux__)
    struct sysinfo info;
    if (sysinfo(&info) == 0) {
        return (double)info.totalram * (double)info.mem_unit;
    }
#elif defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_size > 0) {
        return (double)pages * (double)page_size;
    }
#endif
    return 0.0;
}

double tsc_os_freemem(void) {
#if defined(__linux__)
    struct sysinfo info;
    if (sysinfo(&info) == 0) {
        return (double)info.freeram * (double)info.mem_unit;
    }
#elif defined(_SC_AVPHYS_PAGES) && defined(_SC_PAGESIZE)
    long pages = sysconf(_SC_AVPHYS_PAGES);
    long page_size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_size > 0) {
        return (double)pages * (double)page_size;
    }
#endif
    return 0.0;
}

double tsc_os_uptime(void) {
#if defined(__linux__)
    struct sysinfo info;
    if (sysinfo(&info) == 0) {
        return (double)info.uptime;
    }
#endif
    return 0.0;
}

tsc_array_t* tsc_os_loadavg(void) {
    double values[3] = { 0.0, 0.0, 0.0 };
#if defined(__linux__)
    struct sysinfo info;
    if (sysinfo(&info) == 0) {
        values[0] = (double)info.loads[0] / 65536.0;
        values[1] = (double)info.loads[1] / 65536.0;
        values[2] = (double)info.loads[2] / 65536.0;
    }
#endif
    tsc_array_t* a = tsc_array_new(sizeof(double), 3);
    for (size_t i = 0; i < 3; i++) {
        tsc_array_push_raw(a, &values[i]);
    }
    return a;
}

/* The complete actual List settles before ordinary encoding Get. Non-object
 * options and non-string/unknown encodings select the Node UTF-8 default. */
static tsc_value_t os_user_info(const tsc_str_t* encoding) {
    struct passwd record, *pw = NULL;
    long configured = sysconf(_SC_GETPW_R_SIZE_MAX);
    size_t capacity = configured > 0 ? (size_t)configured : 1024;
    char* volatile storage = NULL;
    int status;
    for(;;) {
        storage=TSC_GC_MALLOC(capacity);
        status=getpwuid_r(geteuid(),&record,storage,capacity,&pw);
        if(status!=ERANGE)break;
        if(capacity>SIZE_MAX/2)break;
        capacity*=2;
    }
    if(status || !pw || !pw->pw_name || !pw->pw_dir)
        tsc_throw_error(TSC_ERROR_ERROR,tsc_str_from_cstr("os.userInfo account failure cannot be represented"));
    tsc_object_t* volatile out = tsc_object_new_with_prototype(tsc_value_null());
    (void)tsc_value_create_data_property(tsc_value_object(out),tsc_value_string(tsc_str_from_lit("uid",3)),tsc_value_num((double)pw->pw_uid));
    (void)tsc_value_create_data_property(tsc_value_object(out),tsc_value_string(tsc_str_from_lit("gid",3)),tsc_value_num((double)pw->pw_gid));
    const char* names[] = {"username", "homedir", "shell"};
    const char* fields[] = {pw->pw_name,pw->pw_dir,pw->pw_shell ? pw->pw_shell : ""};
    bool buffer_encoding = encoding && str_lit_eq(encoding, "buffer");
    for (size_t index = 0; index < sizeof(names)/sizeof(names[0]); ++index) {
        tsc_buffer_t* volatile bytes = tsc_buffer_alloc(strlen(fields[index]), 0);
        if(bytes->len)memcpy(bytes->data,fields[index],bytes->len);
        tsc_value_t value = buffer_encoding ? tsc_value_buffer(bytes)
            : tsc_value_string(tsc_buffer_to_string(bytes, encoding));
        void* volatile root = tsc_value_gc_root(value);
        (void)tsc_value_create_data_property(tsc_value_object(out),tsc_value_string(tsc_str_from_cstr(names[index])),value);
        (void)root;
    }
    (void)storage;return tsc_value_object(out);
}

static tsc_value_t os_user_info_apply(void* environment,tsc_value_t receiver,tsc_array_t* arguments) {
    (void)environment;(void)receiver;
    tsc_value_t options = arguments && arguments->len ? TSC_ARR(tsc_value_t,arguments,0) : tsc_value_undefined();
    void* volatile options_root = tsc_value_gc_root(options);
    tsc_value_t value = !value_is_null_value(options) && str_lit_eq(tsc_value_typeof(options),"object")
        ? tsc_value_get_prop(options,tsc_str_from_lit("encoding",8)) : tsc_value_undefined();
    void* volatile value_root = tsc_value_gc_root(value);
    tsc_str_t* volatile encoding = value_is_box(value) && value_tag(value)==TSC_VALUE_TAG_STRING
        ? tsc_str_to_lower(tsc_value_as_string(value)) : NULL;
    if(encoding && (str_lit_eq(encoding,"base64url") || str_lit_eq(encoding,"ucs2") ||
        str_lit_eq(encoding,"ucs-2") || str_lit_eq(encoding,"utf16le") || str_lit_eq(encoding,"utf-16le")))
        tsc_throw_error(TSC_ERROR_ERROR,tsc_str_from_cstr("os.userInfo encoding cannot be represented"));
    if(encoding && !str_lit_eq(encoding,"buffer") && !tsc_buffer_is_encoding(encoding))encoding=NULL;
    tsc_value_t result=os_user_info(encoding);
    (void)options_root;(void)value_root;return result;
}

tsc_value_t tsc_os_user_info_function(void) {
    return tsc_value_function_named_kind(os_user_info_apply,os_user_info_apply,NULL,1,
        tsc_str_from_lit("userInfo",8),TSC_FUNCTION_IDENTITY_BUILTIN);
}

#if !defined(_WIN32)
#include <ifaddrs.h>
#include <net/if.h>
#if defined(__linux__)
#include <netpacket/packet.h>
#elif defined(__APPLE__)
#include <net/if_dl.h>
#endif

static int ipv4_netmask_to_prefix(struct in_addr mask) {
    uint32_t val = ntohl(mask.s_addr);
    int prefix = 0;
    while (val > 0) {
        if (val & 0x80000000) {
            prefix++;
            val <<= 1;
        } else {
            break;
        }
    }
    return prefix;
}

static int ipv6_netmask_to_prefix(const uint8_t mask[16]) {
    int prefix = 0;
    for (int i = 0; i < 16; i++) {
        uint8_t byte = mask[i];
        while (byte > 0) {
            if (byte & 0x80) {
                prefix++;
                byte <<= 1;
            } else {
                break;
            }
        }
        if (mask[i] != 255) {
            break;
        }
    }
    return prefix;
}

static void get_mac_address(struct ifaddrs* head, const char* ifa_name, char* mac_out) {
    strcpy(mac_out, "00:00:00:00:00:00");
    for (struct ifaddrs* ifa = head; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL || ifa->ifa_name == NULL) continue;
        if (strcmp(ifa->ifa_name, ifa_name) != 0) continue;

#if defined(__linux__)
        if (ifa->ifa_addr->sa_family == AF_PACKET) {
            struct sockaddr_ll* sll = (struct sockaddr_ll*)ifa->ifa_addr;
            if (sll->sll_halen == 6) {
                snprintf(mac_out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
                        sll->sll_addr[0], sll->sll_addr[1], sll->sll_addr[2],
                        sll->sll_addr[3], sll->sll_addr[4], sll->sll_addr[5]);
                return;
            }
        }
#elif defined(__APPLE__)
        if (ifa->ifa_addr->sa_family == AF_LINK) {
            struct sockaddr_dl* sdl = (struct sockaddr_dl*)ifa->ifa_addr;
            if (sdl->sdl_alen == 6) {
                unsigned char* ptr = (unsigned char*)LLADDR(sdl);
                snprintf(mac_out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
                        ptr[0], ptr[1], ptr[2], ptr[3], ptr[4], ptr[5]);
                return;
            }
        }
#endif
    }
}
#endif

tsc_value_t tsc_os_network_interfaces(void) {
    tsc_object_t* out = tsc_object_new();
#if !defined(_WIN32)
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) == -1) {
        return tsc_value_object(out);
    }

    struct ifaddrs *ifa;
    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL || ifa->ifa_name == NULL) {
            continue;
        }

        int family = ifa->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6) {
            continue;
        }

        // Get/create array for the interface name
        tsc_str_t* name_str = tsc_str_from_cstr(ifa->ifa_name);
        tsc_array_t* arr = NULL;
        if (tsc_object_has(out, name_str)) {
            tsc_value_t val = tsc_object_get(out, name_str);
            arr = tsc_value_as_array(val);
        } else {
            arr = tsc_array_new(sizeof(tsc_value_t), 0);
            tsc_object_set(out, name_str, tsc_value_array(arr));
        }

        // Create the record object
        tsc_object_t* record = tsc_object_new();

        // 1. address & netmask & family & cidr
        char ip_str[INET6_ADDRSTRLEN] = {0};
        char netmask_str[INET6_ADDRSTRLEN] = {0};
        int prefix = 0;

        if (family == AF_INET) {
            struct sockaddr_in* sa = (struct sockaddr_in*)ifa->ifa_addr;
            inet_ntop(AF_INET, &(sa->sin_addr), ip_str, INET_ADDRSTRLEN);

            tsc_object_set(record, tsc_str_from_lit("family", 6), tsc_value_string(tsc_str_from_lit("IPv4", 4)));
            tsc_object_set(record, tsc_str_from_lit("address", 7), tsc_value_string(tsc_str_from_cstr(ip_str)));

            if (ifa->ifa_netmask && ifa->ifa_netmask->sa_family == AF_INET) {
                struct sockaddr_in* nm = (struct sockaddr_in*)ifa->ifa_netmask;
                inet_ntop(AF_INET, &(nm->sin_addr), netmask_str, INET_ADDRSTRLEN);
                prefix = ipv4_netmask_to_prefix(nm->sin_addr);
            } else {
                strcpy(netmask_str, "0.0.0.0");
            }
            tsc_object_set(record, tsc_str_from_lit("netmask", 7), tsc_value_string(tsc_str_from_cstr(netmask_str)));

            char cidr_str[INET_ADDRSTRLEN + 8];
            snprintf(cidr_str, sizeof(cidr_str), "%s/%d", ip_str, prefix);
            tsc_object_set(record, tsc_str_from_lit("cidr", 4), tsc_value_string(tsc_str_from_cstr(cidr_str)));
        } else if (family == AF_INET6) {
            struct sockaddr_in6* sa6 = (struct sockaddr_in6*)ifa->ifa_addr;
            inet_ntop(AF_INET6, &(sa6->sin6_addr), ip_str, INET6_ADDRSTRLEN);

            tsc_object_set(record, tsc_str_from_lit("family", 6), tsc_value_string(tsc_str_from_lit("IPv6", 4)));
            tsc_object_set(record, tsc_str_from_lit("address", 7), tsc_value_string(tsc_str_from_cstr(ip_str)));

            if (ifa->ifa_netmask && ifa->ifa_netmask->sa_family == AF_INET6) {
                struct sockaddr_in6* nm6 = (struct sockaddr_in6*)ifa->ifa_netmask;
                inet_ntop(AF_INET6, &(nm6->sin6_addr), netmask_str, INET6_ADDRSTRLEN);
                prefix = ipv6_netmask_to_prefix((const uint8_t*)&(nm6->sin6_addr));
            } else {
                strcpy(netmask_str, "::");
            }
            tsc_object_set(record, tsc_str_from_lit("netmask", 7), tsc_value_string(tsc_str_from_cstr(netmask_str)));

            char cidr_str[INET6_ADDRSTRLEN + 8];
            snprintf(cidr_str, sizeof(cidr_str), "%s/%d", ip_str, prefix);
            tsc_object_set(record, tsc_str_from_lit("cidr", 4), tsc_value_string(tsc_str_from_cstr(cidr_str)));
        }

        // 2. internal
        bool internal = (ifa->ifa_flags & IFF_LOOPBACK) != 0;
        tsc_object_set(record, tsc_str_from_lit("internal", 8), tsc_value_bool(internal));

        // 3. mac
        char mac_str[18] = {0};
        get_mac_address(ifaddr, ifa->ifa_name, mac_str);
        tsc_object_set(record, tsc_str_from_lit("mac", 3), tsc_value_string(tsc_str_from_cstr(mac_str)));

        // Push record value to array
        tsc_value_t rec_val = tsc_value_object(record);
        tsc_array_push_raw(arr, &rec_val);
    }

    freeifaddrs(ifaddr);
#endif
    return tsc_value_object(out);
}

double tsc_os_get_priority(double pid_double) {
    id_t pid = (id_t)pid_double;
    errno = 0;
    int priority = getpriority(PRIO_PROCESS, pid);
    if (priority == -1 && errno != 0) {
        tsc_throw_str(tsc_str_from_cstr("os.getPriority: failed to get priority"));
    }
    return (double)priority;
}

void tsc_os_set_priority(double pid_double, double priority_double) {
    id_t pid = (id_t)pid_double;
    int priority = (int)priority_double;
    if (priority < -20 || priority > 19) {
        tsc_throw_str(tsc_str_from_cstr("os.setPriority: priority must be between -20 and 19"));
    }
    int res = setpriority(PRIO_PROCESS, pid, priority);
    if (res == -1) {
        tsc_throw_str(tsc_str_from_cstr("os.setPriority: failed to set priority"));
    }
}

double getPriority(double pid, tsc_array_t* ignore) {
    (void)ignore;
    return tsc_os_get_priority(pid);
}

void setPriority(double pid, double priority, tsc_array_t* ignore) {
    (void)ignore;
    tsc_os_set_priority(pid, priority);
}

double tsc_date_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        /* A time value is an integral millisecond Number. Quantize the
         * subsecond integer before converting or adding the epoch component. */
        return (double)ts.tv_sec * 1000.0 + (double)(ts.tv_nsec / 1000000);
    }
    return 0.0;
}

tsc_date_t* tsc_date_new_now(void) {
    return tsc_date_from_ms(tsc_date_now());
}

static double date_time_clip(double ms) {
    if (!isfinite(ms) || fabs(ms) > 8.64e15) return NAN;
    double clipped = trunc(ms);
    return clipped == 0.0 ? 0.0 : clipped;
}

tsc_date_t* tsc_date_from_ms(double ms) {
    tsc_date_t* d = (tsc_date_t*)TSC_GC_MALLOC(sizeof(tsc_date_t));
    d->ms = date_time_clip(ms);
    d->object = NULL;
    return d;
}

double tsc_date_get_time(const tsc_date_t* d) {
    return d ? d->ms : NAN;
}

double tsc_date_set_time(tsc_date_t* d, double ms) {
    if (!d) return NAN;
    d->ms = date_time_clip(ms);
    return d->ms;
}

/* Every calendar integer remains exact until an explicit Number operation.
 * Reuse the shared nearest/even integer-to-binary64 codec rather than GMP's
 * truncating mpz_get_d conversion. */
static double date_integer_number(const mpz_t integer) {
    tsc_bigint_t number;
    mpz_init_set(number.value, integer);
    double result = tsc_bigint_to_number(&number);
    mpz_clear(number.value);
    return result;
}

static double date_day_from_year(double year) {
    mpz_t y, days, quotient;
    mpz_inits(y, days, quotient, NULL);
    mpz_set_d(y, year);
    mpz_sub_ui(days, y, 1970);
    mpz_mul_ui(days, days, 365);
    const unsigned long offsets[] = {1969, 1901, 1601};
    const unsigned long divisors[] = {4, 100, 400};
    for (size_t index = 0; index < sizeof(divisors) / sizeof(divisors[0]); index++) {
        mpz_sub_ui(quotient, y, offsets[index]);
        mpz_fdiv_q_ui(quotient, quotient, divisors[index]);
        if (index == 1) mpz_sub(days, days, quotient);
        else mpz_add(days, days, quotient);
    }
    double result = date_integer_number(days);
    mpz_clears(y, days, quotient, NULL);
    return result;
}

/* Explicit stores preserve each ECMAScript binary64 rounding point, including
 * release builds on targets that otherwise contract multiplication/addition. */
static double date_number_add(double left, double right) {
    volatile double result = left + right;
    return result;
}

static double date_number_multiply(double left, double right) {
    volatile double result = left * right;
    return result;
}

static uint64_t date_number_order(double value) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits >> 63 ? ~bits : bits ^ UINT64_C(0x8000000000000000);
}

static double date_number_from_order(uint64_t order) {
    uint64_t bits = order >> 63 ? order ^ UINT64_C(0x8000000000000000) : ~order;
    double value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static double date_make_day(double year, double month, double date) {
    if (!isfinite(year) || !isfinite(month) || !isfinite(date)) return NAN;
    mpz_t m, quotient, y;
    mpz_inits(m, quotient, y, NULL);
    mpz_set_d(m, trunc(month));
    /* Mathematical floor/modulo precede conversion to Number. A rounded
     * binary64 division by twelve is not this operation at large magnitudes. */
    unsigned long normalized_month = mpz_fdiv_q_ui(quotient, m, 12);
    double normalized_year = date_number_add(trunc(year), date_integer_number(quotient));
    mpz_clears(m, quotient, NULL);
    if (!isfinite(normalized_year)) { mpz_clear(y); return NAN; }
    mpz_set_d(y, normalized_year);
    bool leap = mpz_divisible_ui_p(y, 400) ||
        (mpz_divisible_ui_p(y, 4) && !mpz_divisible_ui_p(y, 100));
    mpz_clear(y);
    const unsigned short month_starts[] = {0,31,59,90,120,151,181,212,243,273,304,334};
    double month_start = month_starts[normalized_month] + (leap && normalized_month >= 2 ? 1 : 0);
    double year_day = date_day_from_year(normalized_year);
    double year_start = date_number_multiply(year_day, 86400000.0);
    double next_year = fabs(normalized_year) < 9007199254740992.0
        ? normalized_year + 1.0 : nextafter(normalized_year, INFINITY);
    double next_start = isfinite(next_year)
        ? date_number_multiply(date_day_from_year(next_year), 86400000.0) : INFINITY;
    if (year_start == INFINITY || next_start == -INFINITY || year_start >= next_start) return NAN;

    /* YearFromTime(t)==y iff TimeFromYear(y)<=t<TimeFromYear(next integral
     * Number). Within that interval Day(t)-DayFromYear(y) is monotone. Search
     * the complete finite Number order for the first month-day witness; this
     * proves representability without a C integer/year bound or assuming an
     * ideal calendar midnight is representable at every binary64 magnitude. */
    uint64_t lower = date_number_order(isfinite(year_start) ? year_start : -DBL_MAX);
    uint64_t upper = date_number_order(isfinite(next_start) ? next_start : DBL_MAX);
    while (lower < upper) {
        uint64_t middle = lower + (upper - lower) / 2;
        double time = date_number_from_order(middle);
        double within_year = date_number_add(floor(time / 86400000.0), -year_day);
        if (within_year < month_start) lower = middle + 1;
        else upper = middle;
    }
    /* Time values are integral Numbers. The first integral value at or above
     * the lower-bound witness is sufficient because the predicate is monotone. */
    double witness = ceil(date_number_from_order(lower));
    double day = floor(witness / 86400000.0);
    if (witness < year_start || witness >= next_start ||
        date_number_add(day, -year_day) != month_start) return NAN;
    return date_number_add(date_number_add(day, trunc(date)), -1.0);
}

static double date_make_time(double hours, double minutes, double seconds, double ms) {
    if (!isfinite(hours) || !isfinite(minutes) || !isfinite(seconds) || !isfinite(ms)) return NAN;
    double result = date_number_add(date_number_multiply(trunc(hours), 3600000.0),
        date_number_multiply(trunc(minutes), 60000.0));
    result = date_number_add(result, date_number_multiply(trunc(seconds), 1000.0));
    return date_number_add(result, trunc(ms));
}

static double date_make_date(double day, double time) {
    if (!isfinite(day) || !isfinite(time)) return NAN;
    double result = date_number_add(date_number_multiply(day, 86400000.0), time);
    return isfinite(result) ? result : NAN;
}

/* Calendar composition happens entirely in Number space. Host time-zone
 * APIs only see the resulting normalized wall time, never source arguments. */
static bool date_host_seconds(double time, time_t* seconds) {
    if (!isfinite(time)) return false;
    double integral = floor(time / 1000.0);
    double limit = ldexp(1.0, (int)(sizeof(time_t) * CHAR_BIT) - 1);
    if (integral < -limit || integral >= limit) return false;
    *seconds = (time_t)integral;
    return true;
}

double tsc_date_local_time(double time) {
    time_t seconds;
    struct tm local;
    if (!date_host_seconds(time, &seconds) || !localtime_r(&seconds, &local)) return time;
    return date_number_add(time, date_number_multiply((double)local.tm_gmtoff, 1000.0));
}

static double date_local_to_utc(double time) {
    if (!isfinite(time)) return NAN;
    time_t seconds;
    struct tm local;
    /* UTC is the fallback where the host cannot supply political rules. This
     * also avoids an undefined cast for arbitrary finite Number inputs. */
    if (!date_host_seconds(time, &seconds) || !gmtime_r(&seconds, &local)) return time;
    local.tm_isdst = -1;
    errno = 0;
    time_t instant = mktime(&local);
    if (instant == (time_t)-1 && errno == EOVERFLOW) return time;
    // -1 is also an ordinary epoch second; it is not an error sentinel alone.
    double offset = date_number_multiply((double)seconds - (double)instant, 1000.0);
    return date_number_add(time, -offset);
}

static double date_update_components(double base_ms, int part, const double* provided, size_t count) {
    if (part < 0 || part > 6 || isnan(base_ms)) return NAN;
    time_t seconds;
    struct tm tm;
    if (!date_host_seconds(base_ms, &seconds) || !gmtime_r(&seconds, &tm)) return NAN;
    double millis = fmod(base_ms, 1000.0);
    if (millis < 0.0) millis += 1000.0;
    double components[] = { (double)tm.tm_year + 1900.0, tm.tm_mon,
        tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, millis };
    const size_t component_count = sizeof(components) / sizeof(components[0]);
    for (size_t index = 0; index < count && (size_t)part + index < component_count; index++) {
        components[(size_t)part + index] = provided[index];
    }
    double day = part <= 2 ? date_make_day(components[0], components[1], components[2])
        : floor(base_ms / 86400000.0);
    return date_make_date(day, date_make_time(components[3], components[4], components[5], components[6]));
}

double tsc_date_set_utc_part(tsc_date_t* d, double base_ms, int part, double a, double b, double c, double e, int arg_count) {
    if (!d || part < 0 || part > 6) return NAN;
    if (isnan(base_ms)) {
        if (part != 0) return NAN;
        base_ms = 0.0;
    }
    const double provided[] = { a, b, c, e };
    size_t count = arg_count > 0 ? (size_t)arg_count : 0;
    const size_t available = sizeof(provided) / sizeof(provided[0]);
    if (count > available) count = available;
    d->ms = date_time_clip(date_update_components(base_ms, part, provided, count));
    return d->ms;
}

double tsc_date_set_local_part(tsc_date_t* d, double wall_ms, int part, double a, double b, double c, double e, int arg_count) {
    if (!d || part < 0 || part > 6) return NAN;
    if (isnan(wall_ms)) {
        if (part != 0) return NAN;
        wall_ms = 0.0;
    }
    const double provided[] = { a, b, c, e };
    size_t count = arg_count > 0 ? (size_t)arg_count : 0;
    const size_t available = sizeof(provided) / sizeof(provided[0]);
    if (count > available) count = available;
    d->ms = date_time_clip(date_local_to_utc(date_update_components(wall_ms, part, provided, count)));
    return d->ms;
}

double tsc_date_set_legacy_year(tsc_date_t* d, double wall_ms, double year) {
    if (!d) return NAN;
    double full_year = trunc(year);
    if (full_year >= 0.0 && full_year <= 99.0) full_year = date_number_add(full_year, 1900.0);
    if (isnan(wall_ms)) wall_ms = 0.0;
    d->ms = date_time_clip(date_local_to_utc(date_update_components(wall_ms, 0, &full_year, 1)));
    return d->ms;
}

static const char* date_weekdays[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char* date_months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

/* Parsing projects grammar elements into the same semantic component order
 * used by the calendar kernel. No source field becomes a host struct tm. */
typedef struct {
    const tsc_str_t* text;
    size_t position;
    double fields[7];
    bool present[7];
    bool has_zone;
    double offset_minutes;
} date_text_record_t;

static const struct {
    char separator;
    size_t width;
    double initial;
    double minimum;
    double maximum;
    int prerequisite;
    bool required;
} date_text_components[] = {
    { 0,   4, 0, -INFINITY, INFINITY, -1, true },
    { '-', 2, 1, 1, 12,               0, false },
    { '-', 2, 1, 1, 31,               1, false },
    { 'T', 2, 0, 0, 24,               0, false },
    { ':', 2, 0, 0, 59,               3, true },
    { ':', 2, 0, 0, 59,               4, false },
    { '.', 3, 0, 0, 999,              5, false },
};

static date_text_record_t date_text_record(const tsc_str_t* text) {
    date_text_record_t record = { .text = text };
    for (size_t index = 0; index < sizeof(record.fields) / sizeof(record.fields[0]); index++)
        record.fields[index] = date_text_components[index].initial;
    return record;
}

static char date_text_peek(const date_text_record_t* record) {
    return record->position < record->text->len ? record->text->data[record->position] : 0;
}

static bool date_text_literal(date_text_record_t* record, const char* literal) {
    size_t length = strlen(literal);
    if (length > record->text->len - record->position ||
        memcmp(record->text->data + record->position, literal, length) != 0) return false;
    record->position += length;
    return true;
}

/* Width zero is an unbounded civil-year digit traversal. Fixed widths are
 * prescribed grammar widths, not limits on the source collection. */
static bool date_text_number(date_text_record_t* record, size_t width, double* out) {
    size_t start = record->position;
    double value = 0;
    while (record->position < record->text->len &&
        (width == 0 || record->position - start < width)) {
        unsigned char ch = (unsigned char)record->text->data[record->position];
        if (ch < '0' || ch > '9') break;
        value = date_number_add(date_number_multiply(value, 10), ch - '0');
        record->position++;
    }
    size_t consumed = record->position - start;
    if (consumed == 0 || (width != 0 && consumed != width)) return false;
    *out = value;
    return true;
}

/* Retain the existing fractional-second extension through the same record:
 * consume the whole digit run, projecting its first millisecond digits. */
static bool date_text_fraction(date_text_record_t* record, double* out) {
    size_t digits = 0;
    double value = 0;
    while (record->position < record->text->len) {
        unsigned char ch = (unsigned char)record->text->data[record->position];
        if (ch < '0' || ch > '9') break;
        if (digits < 3) value = value * 10 + ch - '0';
        digits++;
        record->position++;
    }
    if (digits == 0) return false;
    while (digits < 3) { value *= 10; digits++; }
    *out = value;
    return true;
}

static bool date_text_offset(date_text_record_t* record, bool colon) {
    char sign = date_text_peek(record);
    if (sign != '+' && sign != '-') return false;
    record->position++;
    double hours, minutes;
    if (!date_text_number(record, 2, &hours) ||
        (colon && !date_text_literal(record, ":")) ||
        !date_text_number(record, 2, &minutes) || hours > 23 || minutes > 59) return false;
    record->has_zone = true;
    record->offset_minutes = (sign == '-' ? -1 : 1) * (hours * 60 + minutes);
    return true;
}

static bool date_text_iso(date_text_record_t* record) {
    char sign = date_text_peek(record);
    bool expanded = sign == '+' || sign == '-';
    if (expanded) record->position++;
    if (!date_text_number(record, expanded ? 6 : 4, &record->fields[0])) return false;
    if (sign == '-') {
        if (record->fields[0] == 0) return false;
        record->fields[0] = -record->fields[0];
    }
    record->present[0] = true;
    for (size_t index = 1; index < sizeof(date_text_components) / sizeof(date_text_components[0]); index++) {
        char next = date_text_peek(record);
        bool matches = next == date_text_components[index].separator || (index == 3 && next == 't');
        int prerequisite = date_text_components[index].prerequisite;
        if (!matches) {
            if (date_text_components[index].required && record->present[prerequisite]) return false;
            continue;
        }
        if (!record->present[prerequisite]) return false;
        record->position++;
        bool parsed = index == 6
            ? date_text_fraction(record, &record->fields[index])
            : date_text_number(record, date_text_components[index].width, &record->fields[index]);
        if (!parsed) return false;
        record->present[index] = true;
    }
    if (record->position < record->text->len) {
        if (!record->present[3]) return false;
        if (date_text_peek(record) == 'Z' || date_text_peek(record) == 'z') {
            record->position++;
            record->has_zone = true;
        } else if (!date_text_offset(record, true)) return false;
    }
    return record->position == record->text->len;
}

static bool date_text_name(date_text_record_t* record, const char* const* names, size_t count, double* out) {
    for (size_t index = 0; index < count; index++) {
        size_t length = strlen(names[index]);
        if (length <= record->text->len - record->position &&
            memcmp(record->text->data + record->position, names[index], length) == 0) {
            record->position += length;
            *out = (double)index;
            return true;
        }
    }
    return false;
}

static bool date_text_civil(date_text_record_t* record) {
    double weekday;
    if (!date_text_name(record, date_weekdays, sizeof(date_weekdays) / sizeof(date_weekdays[0]), &weekday)) return false;
    bool utc = date_text_peek(record) == ',';
    if (!date_text_literal(record, utc ? ", " : " ")) return false;
    static const size_t field_order[][3] = { { 1, 2, 0 }, { 2, 1, 0 } };
    const size_t* order = field_order[utc ? 1 : 0];
    for (size_t index = 0; index < sizeof(field_order[0]) / sizeof(field_order[0][0]); index++) {
        size_t field = order[index];
        if (field == 1) {
            if (!date_text_name(record, date_months, sizeof(date_months) / sizeof(date_months[0]), &record->fields[field])) return false;
            record->fields[field]++;
        } else {
            bool negative = field == 0 && date_text_peek(record) == '-';
            if (negative) record->position++;
            size_t start = record->position;
            if (!date_text_number(record, field == 0 ? 0 : date_text_components[field].width, &record->fields[field]) ||
                (field == 0 && record->position - start < 4)) return false;
            if (negative) record->fields[field] = -record->fields[field];
        }
        record->present[field] = true;
        if (!date_text_literal(record, " ")) return false;
    }
    for (size_t field = 3; field <= 5; field++) {
        if (field != 3 && !date_text_literal(record, ":")) return false;
        if (!date_text_number(record, date_text_components[field].width, &record->fields[field])) return false;
        record->present[field] = true;
    }
    if (!date_text_literal(record, " GMT")) return false;
    record->has_zone = true;
    if (!utc) {
        if (!date_text_offset(record, false)) return false;
        if (record->position < record->text->len) {
            if (!date_text_literal(record, " (")) return false;
            while (record->position < record->text->len && date_text_peek(record) != ')') record->position++;
            if (!date_text_literal(record, ")")) return false;
        }
    }
    return record->position == record->text->len;
}

double tsc_date_parse(const tsc_str_t* text) {
    if (!text || text->len == 0) return NAN;
    date_text_record_t record = date_text_record(text);
    if (!date_text_iso(&record)) {
        record = date_text_record(text);
        if (!date_text_civil(&record)) return NAN;
    }
    for (size_t index = 0; index < sizeof(record.fields) / sizeof(record.fields[0]); index++) {
        if (!isfinite(record.fields[index]) || record.fields[index] < date_text_components[index].minimum ||
            record.fields[index] > date_text_components[index].maximum) return NAN;
    }
    if (record.fields[3] == 24 && (record.fields[4] != 0 || record.fields[5] != 0 || record.fields[6] != 0)) return NAN;
    double time = date_make_date(date_make_day(record.fields[0], record.fields[1] - 1, record.fields[2]),
        date_make_time(record.fields[3], record.fields[4], record.fields[5], record.fields[6]));
    if (record.has_zone) time = date_number_add(time, -record.offset_minutes * 60000);
    else if (record.present[3]) time = date_local_to_utc(time);
    return date_time_clip(time);
}

double tsc_date_utc(double year, double month, double day, double hours, double minutes, double seconds, double ms) {
    double full_year = trunc(year);
    if (full_year >= 0.0 && full_year <= 99.0) full_year += 1900.0;
    return date_time_clip(date_make_date(date_make_day(full_year, month, day),
        date_make_time(hours, minutes, seconds, ms)));
}

double tsc_date_local(double year, double month, double day, double hours, double minutes, double seconds, double ms) {
    double full_year = trunc(year);
    if (full_year >= 0.0 && full_year <= 99.0) full_year = date_number_add(full_year, 1900.0);
    double wall_time = date_make_date(date_make_day(full_year, month, day),
        date_make_time(hours, minutes, seconds, ms));
    return date_time_clip(date_local_to_utc(wall_time));
}

double tsc_date_get_utc_part(const tsc_date_t* d, int part) {
    if (!d || isnan(d->ms)) return NAN;
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!gmtime_r(&seconds, &tm)) return NAN;
    switch (part) {
        case 0: return (double)(tm.tm_year + 1900);
        case 1: return (double)tm.tm_mon;
        case 2: return (double)tm.tm_mday;
        case 3: return (double)tm.tm_wday;
        case 4: return (double)tm.tm_hour;
        case 5: return (double)tm.tm_min;
        case 6: return (double)tm.tm_sec;
        case 7: {
            double rem = fmod(d->ms, 1000.0);
            if (rem < 0) rem += 1000.0;
            return floor(rem);
        }
    }
    return NAN;
}

double date_millis_part(const tsc_date_t* d) {
    double rem = fmod(d->ms, 1000.0);
    if (rem < 0) rem += 1000.0;
    return floor(rem);
}

double tsc_date_get_local_part(const tsc_date_t* d, int part) {
    if (!d || isnan(d->ms)) return NAN;
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!localtime_r(&seconds, &tm)) return NAN;
    switch (part) {
        case 0: return (double)(tm.tm_year + 1900);
        case 1: return (double)tm.tm_mon;
        case 2: return (double)tm.tm_mday;
        case 3: return (double)tm.tm_wday;
        case 4: return (double)tm.tm_hour;
        case 5: return (double)tm.tm_min;
        case 6: return (double)tm.tm_sec;
        case 7: return date_millis_part(d);
    }
    return NAN;
}

double tsc_date_get_timezone_offset(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) return NAN;
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm local_tm;
    struct tm utc_tm;
    if (!localtime_r(&seconds, &local_tm) || !gmtime_r(&seconds, &utc_tm)) return NAN;
    time_t local_as_utc = timegm(&local_tm);
    time_t utc_as_utc = timegm(&utc_tm);
    return difftime(utc_as_utc, local_as_utc) / 60.0;
}

/* Sign and decimal magnitude are separate format elements. Civil years have
 * at least four digits; ISO expanded years have a mandatory sign and six. */
static void date_format_year(char* buffer, size_t capacity, int year, bool iso) {
    const bool expanded = iso && (year < 0 || year > 9999);
    const char* sign = year < 0 ? "-" : expanded ? "+" : "";
    unsigned int magnitude = year < 0 ? (unsigned int)(-(int64_t)year) : (unsigned int)year;
    snprintf(buffer, capacity, "%s%0*u", sign, expanded ? 6 : 4, magnitude);
}

tsc_str_t* tsc_date_to_iso_string(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) tsc_throw_error(TSC_ERROR_RANGE, tsc_str_from_lit("Invalid time value", 18));
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!gmtime_r(&seconds, &tm)) tsc_throw_error(TSC_ERROR_RANGE, tsc_str_from_lit("Invalid time value", 18));
    double rem = fmod(d->ms, 1000.0);
    if (rem < 0) rem += 1000.0;
    char year[16];
    date_format_year(year, sizeof(year), tm.tm_year + 1900, true);
    char buf[32];
    snprintf(
        buf,
        sizeof(buf),
        "%s-%02d-%02dT%02d:%02d:%02d.%03dZ",
        year,
        tm.tm_mon + 1,
        tm.tm_mday,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec,
        (int)floor(rem)
    );
    return tsc_str_from_cstr(buf);
}

tsc_value_t tsc_date_to_json(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) return tsc_value_null();
    return tsc_value_string(tsc_date_to_iso_string(d));
}

tsc_str_t* tsc_date_to_utc_string(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) return tsc_str_from_lit("Invalid Date", 12);
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!gmtime_r(&seconds, &tm)) return tsc_str_from_lit("Invalid Date", 12);
    char year[16];
    date_format_year(year, sizeof(year), tm.tm_year + 1900, false);
    char buf[40];
    snprintf(
        buf,
        sizeof(buf),
        "%s, %02d %s %s %02d:%02d:%02d GMT",
        date_weekdays[tm.tm_wday],
        tm.tm_mday,
        date_months[tm.tm_mon],
        year,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec
    );
    return tsc_str_from_cstr(buf);
}

tsc_str_t* tsc_date_to_date_string(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) return tsc_str_from_lit("Invalid Date", 12);
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!localtime_r(&seconds, &tm)) return tsc_str_from_lit("Invalid Date", 12);
    char year[16];
    date_format_year(year, sizeof(year), tm.tm_year + 1900, false);
    char buf[24];
    snprintf(
        buf,
        sizeof(buf),
        "%s %s %02d %s",
        date_weekdays[tm.tm_wday],
        date_months[tm.tm_mon],
        tm.tm_mday,
        year
    );
    return tsc_str_from_cstr(buf);
}

tsc_str_t* tsc_date_to_time_string(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) return tsc_str_from_lit("Invalid Date", 12);
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!localtime_r(&seconds, &tm)) return tsc_str_from_lit("Invalid Date", 12);

    int offset_minutes = (int)-tsc_date_get_timezone_offset(d);
    char sign = offset_minutes < 0 ? '-' : '+';
    if (offset_minutes < 0) offset_minutes = -offset_minutes;
    int offset_hours = offset_minutes / 60;
    int offset_remainder = offset_minutes % 60;
    const char* zone_name = offset_minutes == 0 ? "Coordinated Universal Time" : "Local Time";

    char buf[72];
    snprintf(
        buf,
        sizeof(buf),
        "%02d:%02d:%02d GMT%c%02d%02d (%s)",
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec,
        sign,
        offset_hours,
        offset_remainder,
        zone_name
    );
    return tsc_str_from_cstr(buf);
}

tsc_str_t* tsc_date_to_locale_string(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) return tsc_str_from_lit("Invalid Date", 12);
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!localtime_r(&seconds, &tm)) return tsc_str_from_lit("Invalid Date", 12);

    int hour = tm.tm_hour % 12;
    if (hour == 0) hour = 12;
    const char* ampm = tm.tm_hour < 12 ? "AM" : "PM";
    char buf[32];
    snprintf(
        buf,
        sizeof(buf),
        "%d/%d/%04d, %d:%02d:%02d %s",
        tm.tm_mon + 1,
        tm.tm_mday,
        tm.tm_year + 1900,
        hour,
        tm.tm_min,
        tm.tm_sec,
        ampm
    );
    return tsc_str_from_cstr(buf);
}

tsc_str_t* tsc_date_to_locale_date_string(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) return tsc_str_from_lit("Invalid Date", 12);
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!localtime_r(&seconds, &tm)) return tsc_str_from_lit("Invalid Date", 12);

    char buf[16];
    snprintf(buf, sizeof(buf), "%d/%d/%04d", tm.tm_mon + 1, tm.tm_mday, tm.tm_year + 1900);
    return tsc_str_from_cstr(buf);
}

tsc_str_t* tsc_date_to_locale_time_string(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) return tsc_str_from_lit("Invalid Date", 12);
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!localtime_r(&seconds, &tm)) return tsc_str_from_lit("Invalid Date", 12);

    int hour = tm.tm_hour % 12;
    if (hour == 0) hour = 12;
    const char* ampm = tm.tm_hour < 12 ? "AM" : "PM";
    char buf[16];
    snprintf(buf, sizeof(buf), "%d:%02d:%02d %s", hour, tm.tm_min, tm.tm_sec, ampm);
    return tsc_str_from_cstr(buf);
}

tsc_str_t* tsc_date_to_string(const tsc_date_t* d) {
    if (!d || isnan(d->ms)) return tsc_str_from_lit("Invalid Date", 12);
    double seconds_double = floor(d->ms / 1000.0);
    time_t seconds = (time_t)seconds_double;
    struct tm tm;
    if (!localtime_r(&seconds, &tm)) return tsc_str_from_lit("Invalid Date", 12);

    int offset_minutes = (int)-tsc_date_get_timezone_offset(d);
    char sign = offset_minutes < 0 ? '-' : '+';
    if (offset_minutes < 0) offset_minutes = -offset_minutes;
    int offset_hours = offset_minutes / 60;
    int offset_remainder = offset_minutes % 60;
    const char* zone_name = offset_minutes == 0 ? "Coordinated Universal Time" : "Local Time";

    char year[16];
    date_format_year(year, sizeof(year), tm.tm_year + 1900, false);
    char buf[96];
    snprintf(
        buf,
        sizeof(buf),
        "%s %s %02d %s %02d:%02d:%02d GMT%c%02d%02d (%s)",
        date_weekdays[tm.tm_wday],
        date_months[tm.tm_mon],
        tm.tm_mday,
        year,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec,
        sign,
        offset_hours,
        offset_remainder,
        zone_name
    );
    return tsc_str_from_cstr(buf);
}

typedef struct {size_t value_offset,root_offset,present_offset;const char* name;bool enumerable;} error_value_field_t;
static const error_value_field_t error_value_fields[]={
#define TSC_ERROR_VALUE_FIELD(name, property, enumerable) {offsetof(tsc_error_t,name),offsetof(tsc_error_t,name##_gc_root),offsetof(tsc_error_t,name##_present),#property,enumerable},
#include "tsc_error_values.def"
#undef TSC_ERROR_VALUE_FIELD
};
void tsc_error_set_value_field(tsc_error_t* error,tsc_error_value_field_t field,tsc_value_t value){
    if(!error||(size_t)field>=sizeof(error_value_fields)/sizeof(error_value_fields[0]))abort();
    const error_value_field_t* descriptor=&error_value_fields[field];
    *(void**)((char*)error+descriptor->root_offset)=tsc_value_gc_root(value);
    *(tsc_value_t*)((char*)error+descriptor->value_offset)=value;
    *(bool*)((char*)error+descriptor->present_offset)=true;
    if(error->object){
        (void)tsc_object_define(error->object,tsc_str_from_cstr(descriptor->name),value,true,descriptor->enumerable,true);
        *(void**)((char*)error+descriptor->root_offset)=NULL;
    }
}
void tsc_error_publish_value_fields(tsc_error_t* error,tsc_object_t* object){
    for(size_t field=0;field<sizeof(error_value_fields)/sizeof(error_value_fields[0]);++field){
        const error_value_field_t* descriptor=&error_value_fields[field];
        if(!*(bool*)((char*)error+descriptor->present_offset))continue;
        tsc_value_t value=*(tsc_value_t*)((char*)error+descriptor->value_offset);
        (void)tsc_object_define(object,tsc_str_from_cstr(descriptor->name),value,true,descriptor->enumerable,true);
        *(void**)((char*)error+descriptor->root_offset)=NULL;
    }
}
tsc_error_t* tsc_error_new(tsc_str_t* message) {
    return tsc_error_new_named(tsc_str_from_lit("Error", 5), message);
}

tsc_error_t* tsc_error_new_named(tsc_str_t* name, tsc_str_t* message) {
    tsc_error_t* volatile e = (tsc_error_t*)TSC_GC_MALLOC(sizeof(tsc_error_t));
    e->name = name ? name : tsc_str_from_lit("Error", 5);
    for(size_t field=0;field<sizeof(error_value_fields)/sizeof(error_value_fields[0]);++field){
        const error_value_field_t* descriptor=&error_value_fields[field];
        *(tsc_value_t*)((char*)e+descriptor->value_offset)=tsc_value_undefined();
        *(void**)((char*)e+descriptor->root_offset)=NULL;
        *(bool*)((char*)e+descriptor->present_offset)=false;
    }
    e->is_suppressed = false;
    e->object = NULL;
    if(message)tsc_error_set_value_field(e,TSC_ERROR_VALUE_FIELD_message,tsc_value_string(message));
    return e;
}

typedef struct {tsc_error_value_field_t field;tsc_value_t value;} error_value_input_t;
static tsc_error_t* error_new_values(tsc_str_t* name,const char* default_name,tsc_str_t* message,const error_value_input_t* values,size_t count){
    void* volatile roots[count?count:1];
    for(size_t index=0;index<count;++index)roots[index]=tsc_value_gc_root(values[index].value);
    tsc_error_t* volatile error=tsc_error_new_named(name?name:tsc_str_from_cstr(default_name),message);
    for(size_t index=0;index<count;++index)tsc_error_set_value_field(error,values[index].field,values[index].value);
    (void)roots;return error;
}
tsc_error_t* tsc_error_new_named_cause(tsc_str_t* name,tsc_str_t* message,tsc_value_t cause){
    const error_value_input_t values[]={{TSC_ERROR_VALUE_FIELD_cause,cause}};
    return error_new_values(name,"Error",message,values,sizeof(values)/sizeof(values[0]));
}
tsc_error_t* tsc_aggregate_error_new(tsc_array_t* errors,tsc_str_t* message){
    tsc_error_t* volatile error=tsc_error_new_named(tsc_str_from_lit("AggregateError",14),message);
    tsc_error_set_value_field(error,TSC_ERROR_VALUE_FIELD_errors,tsc_value_array(errors?errors:tsc_array_new(sizeof(tsc_value_t),1)));return error;
}
tsc_error_t* tsc_aggregate_error_new_cause(tsc_array_t* errors,tsc_str_t* message,tsc_value_t cause){
    const error_value_input_t values[]={{TSC_ERROR_VALUE_FIELD_cause,cause}};
    tsc_error_t* volatile error=error_new_values(NULL,"AggregateError",message,values,sizeof(values)/sizeof(values[0]));
    tsc_error_set_value_field(error,TSC_ERROR_VALUE_FIELD_errors,tsc_value_array(errors?errors:tsc_array_new(sizeof(tsc_value_t),1)));return error;
}
tsc_error_t* tsc_suppressed_error_new(tsc_value_t primary,tsc_value_t suppressed,tsc_str_t* message){
    const error_value_input_t values[]={{TSC_ERROR_VALUE_FIELD_error,primary},{TSC_ERROR_VALUE_FIELD_suppressed,suppressed}};
    tsc_error_t* error=error_new_values(NULL,"SuppressedError",message,values,sizeof(values)/sizeof(values[0]));
    error->is_suppressed=true;return error;
}

/* Diagnostics inspect ordinary data descriptors without invoking user accessors. */
tsc_str_t* tsc_error_diagnostic_string(const tsc_error_t* e){
    if(!e||!e->object)return tsc_error_to_string(e);
    tsc_str_t* volatile name=e->name;
    tsc_str_t* volatile message=tsc_str_from_lit("",0);
    tsc_value_t object=tsc_value_object(e->object);void* volatile root=tsc_value_gc_root(object);
    tsc_value_t descriptor=tsc_value_get_own_property_descriptor(object,tsc_str_from_lit("name",4));
    tsc_value_t value=tsc_value_is_undefined(descriptor)?tsc_value_undefined():tsc_value_get_prop(descriptor,tsc_str_from_lit("value",5));
    if(value_is_box(value)&&value_tag(value)==TSC_VALUE_TAG_STRING)name=tsc_value_as_string(value);
    descriptor=tsc_value_get_own_property_descriptor(object,tsc_str_from_lit("message",7));
    value=tsc_value_is_undefined(descriptor)?tsc_value_undefined():tsc_value_get_prop(descriptor,tsc_str_from_lit("value",5));
    if(value_is_box(value)&&value_tag(value)==TSC_VALUE_TAG_STRING)message=tsc_value_as_string(value);
    (void)root;
    if(name->len==0)return message;
    if(message->len==0)return name;
    return tsc_str_concat_n(3,name,tsc_str_from_lit(": ",2),message);
}

tsc_str_t* tsc_error_to_string(const tsc_error_t* e) {
    if (!e) return tsc_str_from_lit("Error", 5);
    if(e->object)return tsc_value_to_string(tsc_value_object(e->object));
    tsc_str_t* name = e->name ? e->name : tsc_str_from_lit("Error", 5);
    tsc_str_t* message = e->message_present ? tsc_value_to_string(e->message) : tsc_str_from_lit("", 0);
    if (name->len == 0) return message;
    if (message->len == 0) return name;
    return tsc_str_concat_n(3, name, tsc_str_from_lit(": ", 2), message);
}

tsc_str_t* tsc_path_extname(const tsc_str_t* p) {
    for (size_t i = p->len; i > 0; i--) {
        char c = p->data[i - 1];
        if (c == '/') break;
        if (c == '.') {
            if (i == 1 || p->data[i - 2] == '/') return tsc_str_from_lit("", 0);
            tsc_str_t* r = str_alloc(p->len - (i - 1));
            memcpy((char*)r->data, p->data + (i - 1), p->len - (i - 1));
            return r;
        }
    }
    return tsc_str_from_lit("", 0);
}

tsc_str_t* path_str_slice(const tsc_str_t* p, size_t start, size_t len) {
    if (!p || start > p->len) return tsc_str_from_lit("", 0);
    if (start + len > p->len) len = p->len - start;
    tsc_str_t* out = str_alloc(len);
    memcpy((char*)out->data, p->data + start, len);
    return out;
}

tsc_value_t tsc_path_parse(const tsc_str_t* p) {
    tsc_object_t* out = tsc_object_new();
    if (!p) p = tsc_str_from_lit("", 0);
    tsc_str_t* root = tsc_path_is_absolute(p) ? tsc_str_from_lit("/", 1) : tsc_str_from_lit("", 0);
    tsc_str_t* dir = tsc_path_dirname(p);
    if (str_lit_eq(dir, ".") && !tsc_path_is_absolute(p)) dir = tsc_str_from_lit("", 0);
    tsc_str_t* base = tsc_path_basename(p);
    tsc_str_t* ext = tsc_path_extname(base);
    size_t name_len = base->len >= ext->len ? base->len - ext->len : base->len;
    tsc_str_t* name = path_str_slice(base, 0, name_len);
    tsc_object_set(out, tsc_str_from_lit("root", 4), tsc_value_string(root));
    tsc_object_set(out, tsc_str_from_lit("dir", 3), tsc_value_string(dir));
    tsc_object_set(out, tsc_str_from_lit("base", 4), tsc_value_string(base));
    tsc_object_set(out, tsc_str_from_lit("ext", 3), tsc_value_string(ext));
    tsc_object_set(out, tsc_str_from_lit("name", 4), tsc_value_string(name));
    return tsc_value_object(out);
}

tsc_str_t* path_get_string_prop(tsc_value_t object, const char* key, size_t key_len) {
    if (!value_is_box(object) || value_tag(object) != TSC_VALUE_TAG_OBJECT) return NULL;
    tsc_value_t value = tsc_object_get((tsc_object_t*)value_ptr(object), tsc_str_from_lit(key, key_len));
    if (tsc_value_is_nullish(value)) return NULL;
    return tsc_value_to_string(value);
}

tsc_str_t* tsc_path_format(tsc_value_t path_object) {
    tsc_str_t* root = path_get_string_prop(path_object, "root", 4);
    tsc_str_t* dir = path_get_string_prop(path_object, "dir", 3);
    tsc_str_t* base = path_get_string_prop(path_object, "base", 4);
    if (!base) {
        tsc_str_t* name = path_get_string_prop(path_object, "name", 4);
        tsc_str_t* ext = path_get_string_prop(path_object, "ext", 3);
        if (!name) name = tsc_str_from_lit("", 0);
        if (!ext) ext = tsc_str_from_lit("", 0);
        base = tsc_str_concat(name, ext);
    }
    if (!root) root = tsc_str_from_lit("", 0);
    if (!dir) dir = tsc_str_from_lit("", 0);
    if (dir->len > 0) {
        if (base->len == 0) return dir;
        if (dir->data[dir->len - 1] == '/') return tsc_str_concat(dir, base);
        return tsc_str_concat_n(3, dir, tsc_str_from_lit("/", 1), base);
    }
    if (root->len > 0) {
        if (base->len == 0) return root;
        if (root->data[root->len - 1] == '/') return tsc_str_concat(root, base);
        return tsc_str_concat_n(3, root, tsc_str_from_lit("/", 1), base);
    }
    return base;
}

double tsc_fs_open_sync(const tsc_str_t* path, const tsc_str_t* flags_str, double flags_num, bool flags_is_num, double mode) {
    char* path_c = tsc_os_cstr(path, "argument 'path'", TSC_OS_TEXT_PATH);
    int open_flags = 0;
    char* flags_c = NULL;
    if (flags_is_num) {
        open_flags = (int)flags_num;
    } else {
        const char* f = "r";
        if (flags_str && flags_str->data) {
            flags_c = tsc_os_cstr(flags_str, "argument 'flags'", TSC_OS_TEXT_FLAGS);
            f = flags_c;
        }
        if (strcmp(f, "r") == 0) {
            open_flags = O_RDONLY;
        } else if (strcmp(f, "r+") == 0) {
            open_flags = O_RDWR;
        } else if (strcmp(f, "rs") == 0) {
            open_flags = O_RDONLY | O_SYNC;
        } else if (strcmp(f, "rs+") == 0) {
            open_flags = O_RDWR | O_SYNC;
        } else if (strcmp(f, "w") == 0) {
            open_flags = O_WRONLY | O_CREAT | O_TRUNC;
        } else if (strcmp(f, "wx") == 0 || strcmp(f, "xw") == 0) {
            open_flags = O_WRONLY | O_CREAT | O_TRUNC | O_EXCL;
        } else if (strcmp(f, "w+") == 0) {
            open_flags = O_RDWR | O_CREAT | O_TRUNC;
        } else if (strcmp(f, "wx+") == 0 || strcmp(f, "xw+") == 0) {
            open_flags = O_RDWR | O_CREAT | O_TRUNC | O_EXCL;
        } else if (strcmp(f, "a") == 0) {
            open_flags = O_WRONLY | O_CREAT | O_APPEND;
        } else if (strcmp(f, "ax") == 0 || strcmp(f, "xa") == 0) {
            open_flags = O_WRONLY | O_CREAT | O_APPEND | O_EXCL;
        } else if (strcmp(f, "a+") == 0) {
            open_flags = O_RDWR | O_CREAT | O_APPEND;
        } else if (strcmp(f, "ax+") == 0 || strcmp(f, "xa+") == 0) {
            open_flags = O_RDWR | O_CREAT | O_APPEND | O_EXCL;
        } else if (strcmp(f, "as") == 0) {
            open_flags = O_WRONLY | O_CREAT | O_APPEND | O_SYNC;
        } else if (strcmp(f, "as+") == 0) {
            open_flags = O_RDWR | O_CREAT | O_APPEND | O_SYNC;
        } else {
            char err_msg[256];
            snprintf(err_msg, sizeof(err_msg), "fs.openSync: unsupported flags '%s'", f);
            free(flags_c);
            free(path_c);
            tsc_throw_str(tsc_str_from_cstr(err_msg));
            return -1.0;
        }
    }
    mode_t open_mode = 0666;
    if (mode >= 0) {
        open_mode = (mode_t)mode;
    }
    free(flags_c);
    int fd = open(path_c, open_flags, open_mode);
    free(path_c);
    if (fd < 0) {
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "fs.openSync: could not open file, %s", strerror(errno));
        tsc_throw_str(tsc_str_from_cstr(err_msg));
        return -1.0;
    }
    return (double)fd;
}

static tsc_value_t fs_read_actual(tsc_array_t* args, size_t index) {
    return args && index < args->len ? TSC_ARR(tsc_value_t, args, index) : tsc_value_undefined();
}
static double fs_native_integer(tsc_value_t value, double minimum, double maximum) {
    if (value_is_box(value)) tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("filesystem operation requires a numeric integer"));
    double number = value_as_num(value);
    if (!isfinite(number) || number != floor(number) || number < minimum || number > maximum)
        tsc_throw_error(TSC_ERROR_RANGE, tsc_str_from_cstr("filesystem integer is outside its range"));
    return number;
}
/* One ordered option record serves positional and object-option intake. */
static const char* const fs_read_fields[] = {"offset", "length", "position"};
double tsc_fs_read_sync_values(tsc_array_t* arguments) {
    tsc_array_t* volatile actuals = arguments;
    tsc_value_t buffer = fs_read_actual(actuals, 1);
    void* volatile buffer_root = tsc_value_gc_root(buffer);
    if (!value_is_box(buffer) || value_tag(buffer) != TSC_VALUE_TAG_OBJECT)
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("fs.readSync requires an ArrayBuffer view"));
    tsc_object_t* owner = value_ptr(buffer);
    if (!owner->is_buffer && !owner->is_typed_array && !owner->is_data_view)
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("fs.readSync requires an ArrayBuffer view"));
    tsc_value_t options = fs_read_actual(actuals, 2);
    bool object_options = tsc_value_is_object(options) && !tsc_value_is_callable(options);
    bool options_form = !actuals || actuals->len <= 3 || object_options ||
        (value_is_box(options) && value_tag(options) == TSC_VALUE_TAG_NULL);
    if (options_form && !tsc_value_is_nullish(options) && !object_options)
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("fs.readSync options must be an object"));
    tsc_value_t record[sizeof(fs_read_fields) / sizeof(*fs_read_fields)];
    void* volatile roots[sizeof(record) / sizeof(*record)] = {0};
    for (size_t index = 0; index < sizeof(record) / sizeof(*record); ++index) {
        tsc_value_t value = options_form
            ? (tsc_value_is_nullish(options) ? tsc_value_undefined() : tsc_value_get_prop(options, tsc_str_from_cstr(fs_read_fields[index])))
            : fs_read_actual(actuals, index + 2);
        if (options_form && tsc_value_is_undefined(value)) {
            if (index == 0) value = tsc_value_num(0);
            else if (index == 1) {
                // The default length expression runs before the next Get.
                tsc_value_t bytes = tsc_value_get_prop(buffer, tsc_str_from_lit("byteLength", 10));
                value = tsc_value_sub(bytes, record[0]);
            } else value = tsc_value_null();
        }
        record[index] = value; roots[index] = tsc_value_gc_root(value);
    }
    double offset = tsc_value_is_undefined(record[0]) ? 0 : fs_native_integer(record[0], 0, 9007199254740991.0);
    int32_t length = tsc_to_int32(tsc_value_to_number(record[1]));
    int64_t position = -1;
    if (!tsc_value_is_nullish(record[2])) {
        if (value_is_box(record[2]) && value_tag(record[2]) == TSC_VALUE_TAG_BIGINT) {
            const tsc_bigint_t* integer = value_ptr(record[2]);
            mpz_t maximum; mpz_init_set_ui(maximum, INT64_MAX);
            if (length >= 0) mpz_sub_ui(maximum, maximum, (unsigned long)length);
            else mpz_add_ui(maximum, maximum, (unsigned long)(-(int64_t)length));
            bool valid = mpz_cmp_si(integer->value, -1) >= 0 && mpz_cmp(integer->value, maximum) <= 0;
            mpz_clear(maximum);
            if (!valid) tsc_throw_error(TSC_ERROR_RANGE, tsc_str_from_cstr("fs.readSync position is outside its range"));
            uint64_t bits = tsc_bigint_to_uint64(integer); memcpy(&position, &bits, sizeof(position));
        } else position = (int64_t)fs_native_integer(record[2], -1, 9007199254740991.0);
    }
    if (length == 0) return 0;
    tsc_value_t public_length = tsc_value_get_prop(buffer, tsc_str_from_lit("byteLength", 10));
    if (tsc_value_eq(public_length, tsc_value_num(0)))
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("fs.readSync view is empty"));
    public_length = tsc_value_get_prop(buffer, tsc_str_from_lit("byteLength", 10));
    if (length < 0 || tsc_value_cmp(tsc_value_num(offset + (double)length), public_length) == 1)
        tsc_throw_error(TSC_ERROR_RANGE, tsc_str_from_cstr("fs.readSync byte range is outside the view"));
    tsc_byte_source_t source = tsc_value_byte_source(buffer, false);
    if (!source.valid) tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("fs.readSync view is detached or out of bounds"));
    if (offset > (double)source.length || (size_t)length > source.length - (size_t)offset)
        tsc_throw_error(TSC_ERROR_RANGE, tsc_str_from_cstr("fs.readSync byte range is outside the backing view"));
    double fd = fs_native_integer(fs_read_actual(actuals, 0), 0, INT_MAX);
    uint8_t* volatile output = source.backing && source.backing->shared
        ? TSC_GC_MALLOC((size_t)length) : source.data + (size_t)offset;
    ssize_t bytes = position == -1 ? read((int)fd, output, (size_t)length)
        : pread((int)fd, output, (size_t)length, (off_t)position);
    if (bytes < 0) {
        int error = errno; char message[256];
        snprintf(message, sizeof(message), "fs.readSync: read failed, %s", strerror(error));
        tsc_throw_error(TSC_ERROR_ERROR, tsc_str_from_cstr(message));
    }
    if (source.backing && source.backing->shared)
        for (size_t index = 0; index < (size_t)bytes; ++index)
            tsc_array_buffer_write_bits(source.backing, source.offset + (size_t)offset + index, 1, true, output[index]);
    (void)buffer_root; (void)roots; (void)actuals; return (double)bytes;
}

double tsc_fs_write_buffer_sync(double fd, const tsc_buffer_t* buffer, double offset, double length, double position, bool position_is_null) {
    int fd_int = (int)fd;
    if (!buffer) {
        tsc_throw_str(tsc_str_from_cstr("fs.writeSync: buffer is null"));
        return 0.0;
    }
    double off_d = offset < 0 ? 0.0 : offset;
    size_t off = (size_t)off_d;
    if (off > buffer->len) {
        tsc_throw_str(tsc_str_from_cstr("fs.writeSync: offset out of bounds"));
        return 0.0;
    }
    double len_d = length < 0 ? (double)(buffer->len - off) : length;
    size_t len = (size_t)len_d;
    if (off + len > buffer->len) {
        tsc_throw_str(tsc_str_from_cstr("fs.writeSync: offset + length out of bounds"));
        return 0.0;
    }
    const uint8_t* ptr = buffer->data + off;
    ssize_t bytes_written = 0;
    if (position_is_null) {
        bytes_written = write(fd_int, ptr, len);
    } else {
        bytes_written = pwrite(fd_int, ptr, len, (off_t)position);
    }
    if (bytes_written < 0) {
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "fs.writeSync: write failed, %s", strerror(errno));
        tsc_throw_str(tsc_str_from_cstr(err_msg));
        return 0.0;
    }
    return (double)bytes_written;
}

double tsc_fs_write_string_sync(double fd, const tsc_str_t* str, double position, bool position_is_null) {
    int fd_int = (int)fd;
    if (!str) {
        tsc_throw_str(tsc_str_from_cstr("fs.writeSync: string is null"));
        return 0.0;
    }
    const char* ptr = str->data;
    size_t len = str->len;
    ssize_t bytes_written = 0;
    if (position_is_null) {
        bytes_written = write(fd_int, ptr, len);
    } else {
        bytes_written = pwrite(fd_int, ptr, len, (off_t)position);
    }
    if (bytes_written < 0) {
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "fs.writeSync: write failed, %s", strerror(errno));
        tsc_throw_str(tsc_str_from_cstr(err_msg));
        return 0.0;
    }
    return (double)bytes_written;
}

double tsc_fs_readv_sync(double fd, const tsc_array_t* buffers, double position, bool position_is_null) {
    int fd_int = (int)fd;
    if (!buffers) {
        tsc_throw_str(tsc_str_from_cstr("fs.readvSync: buffers array is null"));
        return 0.0;
    }
    size_t iovcnt = buffers->len;
    if (iovcnt == 0) {
        return 0.0;
    }
    struct iovec* iov = NULL;
    struct iovec iov_stack[32];
    if (iovcnt > 32) {
        iov = (struct iovec*)malloc(tsc_alloc_size((size_t)(iovcnt), sizeof(struct iovec)));
        if (!iov) {
            tsc_throw_str(tsc_str_from_cstr("fs.readvSync: out of memory"));
            return 0.0;
        }
    } else {
        iov = iov_stack;
    }

    for (size_t i = 0; i < iovcnt; i++) {
        tsc_buffer_t* part = TSC_ARR(tsc_buffer_t*, buffers, i);
        if (!part) {
            if (iovcnt > 32) free(iov);
            tsc_throw_str(tsc_str_from_cstr("fs.readvSync: buffer in array is null"));
            return 0.0;
        }
        iov[i].iov_base = part->data;
        iov[i].iov_len = part->len;
    }

    ssize_t bytes_read = 0;
    if (position_is_null) {
        bytes_read = readv(fd_int, iov, iovcnt);
    } else {
        bytes_read = preadv(fd_int, iov, iovcnt, (off_t)position);
    }
    if (iovcnt > 32) {
        free(iov);
    }
    if (bytes_read < 0) {
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "fs.readvSync: read failed, %s", strerror(errno));
        tsc_throw_str(tsc_str_from_cstr(err_msg));
        return 0.0;
    }
    return (double)bytes_read;
}

double tsc_fs_writev_sync(double fd, const tsc_array_t* buffers, double position, bool position_is_null) {
    int fd_int = (int)fd;
    if (!buffers) {
        tsc_throw_str(tsc_str_from_cstr("fs.writevSync: buffers array is null"));
        return 0.0;
    }
    size_t iovcnt = buffers->len;
    if (iovcnt == 0) {
        return 0.0;
    }
    struct iovec* iov = NULL;
    struct iovec iov_stack[32];
    if (iovcnt > 32) {
        iov = (struct iovec*)malloc(tsc_alloc_size((size_t)(iovcnt), sizeof(struct iovec)));
        if (!iov) {
            tsc_throw_str(tsc_str_from_cstr("fs.writevSync: out of memory"));
            return 0.0;
        }
    } else {
        iov = iov_stack;
    }

    for (size_t i = 0; i < iovcnt; i++) {
        const tsc_buffer_t* part = TSC_ARR(tsc_buffer_t*, buffers, i);
        if (!part) {
            if (iovcnt > 32) free(iov);
            tsc_throw_str(tsc_str_from_cstr("fs.writevSync: buffer in array is null"));
            return 0.0;
        }
        iov[i].iov_base = part->data;
        iov[i].iov_len = part->len;
    }

    ssize_t bytes_written = 0;
    if (position_is_null) {
        bytes_written = writev(fd_int, iov, iovcnt);
    } else {
        bytes_written = pwritev(fd_int, iov, iovcnt, (off_t)position);
    }
    if (iovcnt > 32) {
        free(iov);
    }
    if (bytes_written < 0) {
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "fs.writevSync: write failed, %s", strerror(errno));
        tsc_throw_str(tsc_str_from_cstr(err_msg));
        return 0.0;
    }
    return (double)bytes_written;
}

static size_t find_substring(const char* data, size_t len, size_t start, const char* sub, size_t sub_len) {
    if (sub_len == 0) return start;
    if (start + sub_len > len) return (size_t)-1;
    for (size_t i = start; i <= len - sub_len; i++) {
        if (memcmp(data + i, sub, sub_len) == 0) {
            return i;
        }
    }
    return (size_t)-1;
}

static bool querystring_encode_byte(unsigned char ch) {
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) return false;
    return !(ch == '-' || ch == '.' || ch == '_' || ch == '~' || ch == '!' || ch == '*' || ch == '\'' || ch == '(' || ch == ')');
}

static tsc_str_t* querystring_escape(const tsc_str_t* input) {
    if (!input) return tsc_str_from_lit("", 0);
    size_t out_len = 0;
    for (size_t i = 0; i < input->len; i++) {
        unsigned char ch = (unsigned char)input->data[i];
        out_len += querystring_encode_byte(ch) ? 3 : 1;
    }
    tsc_str_t* out = str_alloc(out_len);
    char* w = (char*)out->data;
    size_t j = 0;
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < input->len; i++) {
        unsigned char ch = (unsigned char)input->data[i];
        if (querystring_encode_byte(ch)) {
            w[j++] = '%';
            w[j++] = hex[ch >> 4];
            w[j++] = hex[ch & 15];
        } else {
            w[j++] = (char)ch;
        }
    }
    out->len = j;
    w[j] = '\0';
    return out;
}

tsc_str_t* tsc_querystring_escape(const tsc_str_t* str) {
    return querystring_escape(str);
}

static tsc_str_t* querystring_unescape(const tsc_str_t* input) {
    if (!input) return tsc_str_from_lit("", 0);
    tsc_str_t* out = str_alloc(input->len);
    char* w = (char*)out->data;
    size_t j = 0;
    for (size_t i = 0; i < input->len; i++) {
        if (input->data[i] == '%' && i + 2 < input->len && url_hex_value(input->data[i + 1]) >= 0 && url_hex_value(input->data[i + 2]) >= 0) {
            int hi = url_hex_value(input->data[i + 1]);
            int lo = url_hex_value(input->data[i + 2]);
            w[j++] = (char)((hi << 4) | lo);
            i += 2;
        } else {
            w[j++] = input->data[i];
        }
    }
    out->len = j;
    w[j] = '\0';
    return out;
}

tsc_str_t* tsc_querystring_unescape(const tsc_str_t* str) {
    return querystring_unescape(str);
}

tsc_value_t tsc_querystring_parse(const tsc_str_t* str, tsc_value_t sep_val, tsc_value_t eq_val, tsc_value_t options_val) {
    (void)options_val;
    tsc_str_t* sep = tsc_value_is_nullish(sep_val) ? tsc_str_from_lit("&", 1) : tsc_value_to_string(sep_val);
    tsc_str_t* eq = tsc_value_is_nullish(eq_val) ? tsc_str_from_lit("=", 1) : tsc_value_to_string(eq_val);

    tsc_value_t obj_val = tsc_value_object_create(tsc_value_null());
    tsc_object_t* obj = (tsc_object_t*)value_ptr(obj_val);

    if (!str || str->len == 0) {
        return obj_val;
    }

    if (sep->len == 0) {
        return obj_val;
    }

    size_t start = 0;
    while (start < str->len) {
        size_t next_sep = find_substring(str->data, str->len, start, sep->data, sep->len);
        size_t segment_end = (next_sep == (size_t)-1) ? str->len : next_sep;

        if (segment_end > start) {
            size_t eq_idx = find_substring(str->data, segment_end, start, eq->data, eq->len);
            tsc_str_t* key = NULL;
            tsc_str_t* val = NULL;
            if (eq_idx == (size_t)-1) {
                key = url_query_decode_range(str->data, start, segment_end);
                val = tsc_str_from_lit("", 0);
            } else {
                key = url_query_decode_range(str->data, start, eq_idx);
                val = url_query_decode_range(str->data, eq_idx + eq->len, segment_end);
            }

            if (tsc_object_has_own(obj, key)) {
                tsc_value_t existing = tsc_object_get(obj, key);
                if (tsc_value_is_array(existing)) {
                    tsc_array_t* arr = tsc_value_as_array(existing);
                    tsc_array_push_value(arr, tsc_value_string(val));
                } else {
                    tsc_array_t* arr = tsc_array_new(sizeof(tsc_value_t), 2);
                    tsc_array_push_value(arr, existing);
                    tsc_array_push_value(arr, tsc_value_string(val));
                    tsc_object_set(obj, key, tsc_value_array(arr));
                }
            } else {
                tsc_object_set(obj, key, tsc_value_string(val));
            }
        }

        if (next_sep == (size_t)-1) break;
        start = next_sep + sep->len;
    }

    return obj_val;
}

tsc_str_t* tsc_querystring_stringify(tsc_value_t obj_val, tsc_value_t sep_val, tsc_value_t eq_val, tsc_value_t options_val) {
    (void)options_val;
    tsc_str_t* sep = tsc_value_is_nullish(sep_val) ? tsc_str_from_lit("&", 1) : tsc_value_to_string(sep_val);
    tsc_str_t* eq = tsc_value_is_nullish(eq_val) ? tsc_str_from_lit("=", 1) : tsc_value_to_string(eq_val);

    if (tsc_value_is_nullish(obj_val) || !value_is_box(obj_val) || value_tag(obj_val) != TSC_VALUE_TAG_OBJECT) {
        return tsc_str_from_lit("", 0);
    }

    tsc_array_t* keys = tsc_value_object_keys(obj_val);
    if (!keys || keys->len == 0) {
        return tsc_str_from_lit("", 0);
    }

    tsc_array_t* pieces = tsc_array_new(sizeof(tsc_str_t*), 4);
    for (size_t i = 0; i < keys->len; i++) {
        tsc_str_t* key = ((tsc_str_t**)keys->data)[i];
        tsc_value_t val = tsc_value_get_prop(obj_val, key);

        if (tsc_value_is_array(val)) {
            tsc_array_t* arr = tsc_value_as_array(val);
            for (size_t j = 0; j < arr->len; j++) {
                tsc_value_t elem = TSC_ARR(tsc_value_t, arr, j);
                tsc_str_t* elem_str = tsc_value_to_string(elem);

                tsc_str_t* encoded_key = querystring_escape(key);
                tsc_str_t* encoded_val = querystring_escape(elem_str);

                tsc_str_t* piece = tsc_str_concat(encoded_key, tsc_str_concat(eq, encoded_val));
                tsc_array_push_raw(pieces, &piece);
            }
        } else {
            tsc_str_t* val_str = tsc_value_to_string(val);

            tsc_str_t* encoded_key = querystring_escape(key);
            tsc_str_t* encoded_val = querystring_escape(val_str);

            tsc_str_t* piece = tsc_str_concat(encoded_key, tsc_str_concat(eq, encoded_val));
            tsc_array_push_raw(pieces, &piece);
        }
    }

    if (pieces->len == 0) {
        return tsc_str_from_lit("", 0);
    }

    size_t total_len = (pieces->len - 1) * sep->len;
    for (size_t i = 0; i < pieces->len; i++) {
        tsc_str_t* p = ((tsc_str_t**)pieces->data)[i];
        total_len += p->len;
    }

    tsc_str_t* out = str_alloc(total_len);
    char* w = (char*)out->data;
    size_t offset = 0;
    for (size_t i = 0; i < pieces->len; i++) {
        if (i > 0) {
            memcpy(w + offset, sep->data, sep->len);
            offset += sep->len;
        }
        tsc_str_t* p = ((tsc_str_t**)pieces->data)[i];
        memcpy(w + offset, p->data, p->len);
        offset += p->len;
    }
    out->len = offset;
    w[offset] = '\0';
    return out;
}


#define TSC_FS_FD_OPERATION(name, has_length, call) \
    static int fs_fd_##name(int fd, off_t length) { return call; }
#include "tsc_fs_operations.def"
#undef TSC_FS_FD_OPERATION
static const struct { const char* name; bool has_length; int (*call)(int,off_t); } fs_fd_operations[] = {
#define TSC_FS_FD_OPERATION(name, has_length, call) { #name, has_length, fs_fd_##name },
#include "tsc_fs_operations.def"
#undef TSC_FS_FD_OPERATION
};
void tsc_fs_fd_sync_values(size_t operation, tsc_array_t* arguments) {
    if (operation >= sizeof(fs_fd_operations) / sizeof(*fs_fd_operations))
        tsc_throw_error(TSC_ERROR_TYPE, tsc_str_from_cstr("unknown filesystem descriptor operation"));
    tsc_array_t* volatile actuals = arguments;
    double fd = fs_native_integer(fs_read_actual(actuals, 0), 0, INT_MAX);
    double length = 0;
    if (fs_fd_operations[operation].has_length) {
        tsc_value_t value = fs_read_actual(actuals, 1);
        if (!tsc_value_is_undefined(value)) length = fs_native_integer(value, 0, 9007199254740991.0);
    }
    if (fs_fd_operations[operation].call((int)fd, (off_t)length) != 0) {
        int error = errno; char message[256];
        snprintf(message, sizeof(message), "fs.%s: %s", fs_fd_operations[operation].name, strerror(error));
        tsc_throw_error(TSC_ERROR_ERROR, tsc_str_from_cstr(message));
    }
    (void)actuals;
}


void tsc_fs_fchmod_sync(double fd, double mode) {
    int fd_int = (int)fd;
    mode_t mode_value = mode < 0 ? 0 : (mode_t)mode;
    int r = fchmod(fd_int, mode_value);
    if (r != 0) {
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "fs.fchmodSync: fchmod failed, %s", strerror(errno));
        tsc_throw_str(tsc_str_from_cstr(err_msg));
    }
}

void tsc_fs_fchown_sync(double fd, double uid, double gid) {
    int fd_int = (int)fd;
    int r = fchown(fd_int, (uid_t)uid, (gid_t)gid);
    if (r != 0) {
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "fs.fchownSync: fchown failed, %s", strerror(errno));
        tsc_throw_str(tsc_str_from_cstr(err_msg));
    }
}

void tsc_fs_futimes_sync(double fd, double atime, double mtime) {
    int fd_int = (int)fd;
    struct timespec times[2];
    times[0] = fs_seconds_to_timespec(atime);
    times[1] = fs_seconds_to_timespec(mtime);
    int r = futimens(fd_int, times);
    if (r != 0) {
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "fs.futimesSync: futimes failed, %s", strerror(errno));
        tsc_throw_str(tsc_str_from_cstr(err_msg));
    }
}

tsc_value_t tsc_crypto_module_value(bool namespace_import){
    crypto_realm_t* realm=crypto_realm();return namespace_import?tsc_value_object(realm->namespace_object):realm->exports;
}
tsc_value_t tsc_crypto_export_value(tsc_str_t* name){return tsc_value_get_prop(tsc_crypto_module_value(true),name);}

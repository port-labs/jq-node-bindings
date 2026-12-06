#include <list>
#include <unordered_map>
#include <assert.h>
#include <string>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <mutex>
#include <vector>

#include "src/binding.h"
#include "oniguruma.h"


// #ifdef DEBUG_MODE
// static bool debug_enabled = true;
// #else
// static bool debug_enabled = false;
// #endif

// #define DEBUG_LOG(fmt, ...) \
//     do { if (debug_enabled) printf("[DEBUG] " fmt "\n", ##__VA_ARGS__); } while (0)

// #define ASYNC_DEBUG_LOG(work, fmt, ...) \
//     do { if (debug_enabled) printf("[DEBUG][ASYNC][%p] " fmt "\n", (jv*)work, ##__VA_ARGS__); } while (0)

// #define CACHE_DEBUG_LOG(cache, fmt, ...) \
//     do { if (debug_enabled) printf("[DEBUG][CACHE][%p] " fmt "\n", (void*)cache, ##__VA_ARGS__); } while (0)

// #define WRAPPER_DEBUG_LOG(wrapper, fmt, ...) \
//     do { if (debug_enabled) printf("[DEBUG][WRAPPER:%p] " fmt "\n", (void*)wrapper, ##__VA_ARGS__); } while (0)
#ifdef ENABLE_DEBUG  // We'll use ENABLE_DEBUG as our flag name
#define DEBUG_ENABLED 1
#else
#define DEBUG_ENABLED 0
#endif

#ifdef ENABLE_DEBUG
#define DEBUG_LOG(fmt, ...) fprintf(stderr, "[DEBUG] " fmt "\n", ##__VA_ARGS__)
#define ASYNC_DEBUG_LOG(work, fmt, ...) fprintf(stderr, "[DEBUG][ASYNC][%p] " fmt "\n", (void*)work, ##__VA_ARGS__)
#define CACHE_DEBUG_LOG(cache, fmt, ...) fprintf(stderr, "[DEBUG][CACHE][%p] " fmt "\n", (void*)cache, ##__VA_ARGS__)
#define WRAPPER_DEBUG_LOG(wrapper, fmt, ...) fprintf(stderr, "[DEBUG][WRAPPER][%p] " fmt "\n", (void*)wrapper, ##__VA_ARGS__)
#else
#define DEBUG_LOG(fmt, ...) ((void)0)
#define ASYNC_DEBUG_LOG(work, fmt, ...) ((void)0)
#define CACHE_DEBUG_LOG(cache, fmt, ...) ((void)0)
#define WRAPPER_DEBUG_LOG(wrapper, fmt, ...) ((void)0)
#endif

static size_t global_cache_size = 100;
static unsigned int global_timeout_sec = 5;

static size_t get_uv_thread_pool_size() {
    const char* uv_threads = getenv("UV_THREADPOOL_SIZE");
    if (uv_threads != nullptr) {
        int thread_count = atoi(uv_threads);
        if (thread_count > 0) {
            return static_cast<size_t>(thread_count);
        }
    }
    return 4;  // libuv's default
}

static size_t validate_cache_size(size_t requested_size) {
    size_t min_size = get_uv_thread_pool_size();
    size_t new_size = std::max(requested_size, min_size);
    if(requested_size < min_size){
        DEBUG_LOG("Requested cache size %zu adjusted to minimum %zu (UV thread pool size)",requested_size,min_size);
        return min_size;
    }
    return new_size;
}

/* err_data and throw_err_cb to get jq error message*/
struct err_data {
    char buf[4096];
};
void throw_err_cb(void* data, jv msg) {
  struct err_data *err_data = (struct err_data *)data;
  if (jv_get_kind(msg) != JV_KIND_STRING)
    msg = jv_dump_string(msg, JV_PRINT_INVALID);
  if (!strncmp(jv_string_value(msg), "jq: error", sizeof("jq: error") - 1))
    snprintf(err_data->buf, sizeof(err_data->buf), "jq: compile error%s", jv_string_value(msg) + strlen("jq: error"));
  if (strchr(err_data->buf, '\n'))
    *(strchr(err_data->buf, '\n')) = '\0';
  jv_free(msg);
}

/* check napi status to throw error if napi_status is not ok */
inline bool CheckNapiStatus(napi_env env, napi_status status, const char* message) {
    if (status != napi_ok) {
        napi_throw_error(env, nullptr, message);
        return false;
    }
    return true;
}

/* jq reports compile errors through the error callback while the program compiles. After that the
 * program is shared through the cache, so its callback must not point at a caller's stack. */
static void discard_err_cb(void*, jv msg) { jv_free(msg); }

/* A cache of compiled jq programs, several per filter.
 * A jq_state runs one call at a time. Each filter keeps a list of idle programs; a caller takes one
 * (or compiles a new one) and gives it back when done. A program in use is on no list, so only its
 * caller can touch it and no per-program lock is needed.
 * The budget counts programs. Only idle programs are freed, least recently used filter first. */
class ProgramCache {
public:
    struct Entry {
        std::string filter;
        std::vector<jq_state*> idle;
        size_t total = 0;  // idle + in use
        std::list<Entry*>::iterator lru_pos;
    };

    /* Returns an idle or newly compiled program for filter, or nullptr with err set. */
    jq_state* acquire(const std::string& filter, Entry** entry_out, std::string& err) {
        Entry* entry;
        {
            std::lock_guard<std::mutex> guard(mutex);
            auto it = entries.find(filter);
            if (it == entries.end()) {
                entry = new Entry();
                entry->filter = filter;
                lru.push_front(entry);
                entry->lru_pos = lru.begin();
                entries.emplace(filter, entry);
            } else {
                entry = it->second;
                lru.splice(lru.begin(), lru, entry->lru_pos);
            }
            *entry_out = entry;
            if (!entry->idle.empty()) {
                jq_state* jq = entry->idle.back();
                entry->idle.pop_back();
                idle_programs--;
                return jq;
            }
            // Count the program before compiling, so the entry isn't dropped meanwhile.
            entry->total++;
            programs++;
        }
        // Compile outside the lock: it is the slow part.
        struct err_data err_msg;
        err_msg.buf[0] = '\0';
        jq_state* jq = jq_init();
        if (jq == nullptr) {
            err = "Failed to initialize jq";
        } else {
            jq_set_error_cb(jq, throw_err_cb, &err_msg);
            if (!jq_compile(jq, filter.c_str())) {
                jq_teardown(&jq);
                err = err_msg.buf[0] ? err_msg.buf : "jq: compile error";
            } else {
                jq_set_error_cb(jq, discard_err_cb, nullptr);
            }
        }
        if (jq == nullptr) {
            std::lock_guard<std::mutex> guard(mutex);
            entry->total--;
            programs--;
            drop_if_empty(entry);
            return nullptr;
        }
        return jq;
    }

    /* Gives a program back. Frees it instead when the filter already has enough idle programs. */
    void release(Entry* entry, jq_state* jq) {
        std::vector<jq_state*> to_free;
        {
            std::lock_guard<std::mutex> guard(mutex);
            if (entry->idle.size() < per_filter_idle_cap) {
                entry->idle.push_back(jq);
                idle_programs++;
            } else {
                to_free.push_back(jq);
                entry->total--;
                programs--;
            }
            evict_idle(to_free);
        }
        for (jq_state* p : to_free) jq_teardown(&p);
    }

    void resize(size_t budget_) {
        std::vector<jq_state*> to_free;
        {
            std::lock_guard<std::mutex> guard(mutex);
            budget = budget_;
            evict_idle(to_free);
        }
        for (jq_state* p : to_free) jq_teardown(&p);
    }

    void set_per_filter_idle_cap(size_t cap) {
        std::lock_guard<std::mutex> guard(mutex);
        per_filter_idle_cap = cap;
    }

private:
    std::mutex mutex;
    std::unordered_map<std::string, Entry*> entries;
    std::list<Entry*> lru;  // most recently used first
    size_t programs = 0;    // all live programs, idle and in use
    size_t idle_programs = 0;
    size_t budget = 100;
    size_t per_filter_idle_cap = 5;

    void drop_if_empty(Entry* entry) {
        if (entry->total != 0) return;
        lru.erase(entry->lru_pos);
        entries.erase(entry->filter);
        delete entry;
    }

    /* Frees idle programs from the least recently used filters until the budget holds. Programs in use
     * are never freed here; they come back through release. Caller holds the lock. */
    void evict_idle(std::vector<jq_state*>& to_free) {
        auto it = lru.end();
        while (programs > budget && idle_programs > 0 && it != lru.begin()) {
            --it;
            Entry* entry = *it;
            while (programs > budget && !entry->idle.empty()) {
                to_free.push_back(entry->idle.back());
                entry->idle.pop_back();
                idle_programs--;
                entry->total--;
                programs--;
            }
            if (entry->total == 0) {
                auto prev = it;
                ++it;  // erase invalidates the current position; step forward, the loop steps back
                lru.erase(prev);
                entries.erase(entry->filter);
                delete entry;
            }
        }
    }
};

static ProgramCache cache;

std::string FromNapiString(napi_env env, napi_value value) {
    size_t str_size;
    size_t str_size_out;
    napi_status status;
    status=napi_get_value_string_utf8(env, value, nullptr, 0, &str_size);
    if(!CheckNapiStatus(env,status,"error loading string lenth")){
        return "";
    }
    char* str = new char[str_size + 1];
    status=napi_get_value_string_utf8(env, value, str, str_size + 1, &str_size_out);
    if(!CheckNapiStatus(env,status,"error loading string")){
        delete[] str;
        return "";
    }

    std::string result(str);
    delete[] str;
    return result;
}

bool jv_object_to_napi(std::string key, napi_env env, jv actual, napi_value ret,std::string& err_msg) {
    jv_kind kind = jv_get_kind(actual);
    napi_value value;
    napi_status status = napi_invalid_arg;
    switch (kind) {
        case JV_KIND_INVALID: {
            jv msg = jv_invalid_get_msg(jv_copy(actual));

            if (jv_get_kind(msg) == JV_KIND_STRING) {
                err_msg = std::string("jq: error: ") + jv_string_value(msg);
                jv_free(msg);
                return false;
            }
            napi_get_undefined(env, &ret);
            return true;
        }
        case JV_KIND_NULL: {
            status=napi_get_null(env, &value);
            break;
        }
        case JV_KIND_TRUE: {
            status=napi_get_boolean(env, true, &value);
            break;
        }
        case JV_KIND_FALSE: {
            status=napi_get_boolean(env, false, &value);
            break;
        }
        case JV_KIND_NUMBER: {
            double num = jv_number_value(actual);
            status=napi_create_double(env, num, &value);
            break;
        }
        case JV_KIND_STRING: {
            status=napi_create_string_utf8(env, jv_string_value(actual), NAPI_AUTO_LENGTH, &value);
            break;
        }
        case JV_KIND_ARRAY: {
            size_t arr_len = jv_array_length(jv_copy(actual));
            status=napi_create_array_with_length(env, arr_len, &value);

            for (size_t i = 0; i < arr_len; i++) {
                jv v = jv_array_get(jv_copy(actual), i);
                bool success = jv_object_to_napi(std::to_string(i), env, v, value,err_msg);
                if(!success){
                    jv_free(v);
                    return false;
                }
                jv_free(v);
            }
            break;
        }
        case JV_KIND_OBJECT: {
            status=napi_create_object(env, &value);

            int iter = jv_object_iter(actual);
            while (jv_object_iter_valid(actual, iter)) {

                jv obj_key = jv_object_iter_key(actual, iter);
                jv obj_value = jv_object_iter_value(actual, iter);

                bool success = jv_object_to_napi(jv_string_value(obj_key), env, obj_value, value,err_msg);
                if(!success){
                    jv_free(obj_key);
                    jv_free(obj_value);
                    return false;
                }

                jv_free(obj_key);
                jv_free(obj_value);

                iter = jv_object_iter_next(actual, iter);
            }
            break;
        }
        // default:
        //     napi_throw_error(env, nullptr, "Unsupported jv type");
        //     break;
    }
    if(status != napi_ok){
        err_msg = "error creating napi object";
        return false;
    }
    napi_set_named_property(env, ret, key.c_str(), value);
    return true;
}

napi_value ExecSync(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2];
    napi_status status;
    status=napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    CheckNapiStatus(env,status,"Error loading info");

    if (argc < 2) {
        napi_throw_type_error(env, nullptr, "Wrong number of arguments. Expected 2.");
        return nullptr;
    }

    std::string json = FromNapiString(env, args[0]);
    if(json == ""){
        napi_throw_error(env, nullptr, "Invalid JSON input");
        return nullptr;
    }
    std::string filter = FromNapiString(env, args[1]);
    if(filter == ""){
        napi_throw_error(env, nullptr, "Invalid filter input");
        return nullptr;
    }

    ProgramCache::Entry* entry;
    std::string compile_err;
    jq_state* jq = cache.acquire(filter, &entry, compile_err);
    if (jq == nullptr) {
        napi_throw_error(env, nullptr, compile_err.c_str());
        return nullptr;
    }

    jv input = jv_parse(json.c_str());
    if (!jv_is_valid(input)) {
        jv_free(input);
        cache.release(entry, jq);
        napi_throw_error(env, nullptr, "Invalid JSON input");
        return nullptr;
    }

    jq_set_input_cb(jq, NULL, NULL);
    jq_start(jq, input, 0);
    jv result = jq_next(jq, global_timeout_sec);

    napi_value ret;
    napi_create_object(env, &ret);
    std::string err_msg_conversion;
    bool success = jv_object_to_napi("value",env,result,ret,err_msg_conversion);
    jv_free(result);
    cache.release(entry, jq);
    if(!success){
        napi_throw_error(env, nullptr, err_msg_conversion.c_str());
        return nullptr;
    }
    return ret;
}

struct AsyncWork {
    /* input */
    std::string json;
    std::string filter;
    unsigned int timeout_sec;
    /* promise */
    napi_deferred deferred;
    napi_async_work async_work;
    /* output */
    bool is_undefined;
    std::string result;
    std::string error;
    bool success;
};

void ExecuteAsync(napi_env env, void* data) {
    AsyncWork* work = static_cast<AsyncWork*>(data);
    ASYNC_DEBUG_LOG(work, "ExecuteAsync started for filter='%s'", work->filter.c_str());

    ProgramCache::Entry* entry;
    jq_state* jq = cache.acquire(work->filter, &entry, work->error);
    if (jq == nullptr) {
        work->success = false;
        return;
    }

    jv input = jv_parse_sized(work->json.c_str(), work->json.size());
    if (!jv_is_valid(input)) {
        work->error = "Invalid JSON input";
        work->success = false;
        jv_free(input);
        cache.release(entry, jq);
        return;
    }
    jq_set_input_cb(jq, NULL, NULL);
    jq_start(jq, input, 0);

    // The result is serialized before the program goes back: its values may share memory with
    // the program's state, and jv reference counts are not thread-safe.
    jv result = jq_next(jq, work->timeout_sec);
    if(jv_get_kind(result) == JV_KIND_INVALID){
        jv msg = jv_invalid_get_msg(jv_copy(result));
        if (jv_get_kind(msg) == JV_KIND_STRING) {
            work->error = std::string("jq: error: ") + jv_string_value(msg);
            work->success=false;
        }else{
            work->is_undefined = true;
            work->success=true;
        }
        jv_free(msg);
        jv_free(result);
    }else{
        jv dump  = jv_dump_string(result, JV_PRINT_INVALID);
        if(jv_is_valid(dump)){
            work->result = jv_string_value(dump);
            work->success = true;
        }else{
            work->error = "failed to get result";
            work->success = false;
        }
        jv_free(dump);
    }
    cache.release(entry, jq);

    ASYNC_DEBUG_LOG(work, "jq execution finished - got result, %s", work->result.c_str());
}

void reject_with_error_message(napi_env env, napi_deferred deferred, std::string error_message){
    napi_value error;
    napi_create_string_utf8(env, error_message.c_str(), NAPI_AUTO_LENGTH, &error);
    napi_value error_obj;
    napi_create_object(env, &error_obj);
    napi_set_named_property(env, error_obj, "message", error);
    napi_reject_deferred(env, deferred, error_obj);
}

void CompleteAsync(napi_env env, napi_status status, void* data) {
    AsyncWork* work = static_cast<AsyncWork*>(data);
   bool cleanup_done = false;

    auto cleanup = [&]() {
        if (!cleanup_done) {
            napi_delete_async_work(env, work->async_work);
            ASYNC_DEBUG_LOG(work, "Deleting AsyncWork");
            delete work;
            cleanup_done = true;
        }
    };

    if(status != napi_ok || !work->success){
        std::string error_message = work->error;
        if(error_message == ""){
            error_message = "Got error from async work";
        }
        reject_with_error_message(env, work->deferred, error_message);
        cleanup();
        return;
    }
    napi_handle_scope scope;
    status = napi_open_handle_scope(env, &scope);
    if (status != napi_ok) {
        reject_with_error_message(env, work->deferred, "Failed to create handle scope");
        cleanup();
        return;
    }

        napi_value ret;

        status=napi_create_object(env, &ret);

        jv result_jv;
        if(work->is_undefined){
            result_jv = jv_invalid();
        }else{
            result_jv= jv_parse(work->result.c_str());
        }
        std::string err_msg_conversion;
        bool success = jv_object_to_napi("value", env, result_jv, ret,err_msg_conversion);
        jv_free(result_jv);

        if(!success){
            reject_with_error_message(env, work->deferred, err_msg_conversion);
            cleanup();
            napi_close_handle_scope(env, scope);
            return;
        }
        napi_resolve_deferred(env, work->deferred, ret);
    cleanup();
    napi_close_handle_scope(env, scope);
}



napi_value ExecAsync(napi_env env, napi_callback_info info) {
    napi_handle_scope scope;

    size_t argc = 3;
    napi_value args[3];
    napi_value promise;

    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    if (argc < 2) {
        napi_throw_type_error(env, nullptr, "Wrong number of arguments. Expected 2.");
        return nullptr;
    }

    AsyncWork* work = new AsyncWork();
    work->json = FromNapiString(env, args[0]);
    if(work->json == ""){
        delete work;
        napi_throw_error(env, nullptr, "Invalid JSON input");
        return nullptr;
    }
    work->filter = FromNapiString(env, args[1]);
    if(work->filter == ""){
        delete work;
        napi_throw_error(env, nullptr, "Invalid filter input");
        return nullptr;
    }

    work->timeout_sec = global_timeout_sec;
    if(argc > 2){
      napi_valuetype valuetype;
      napi_status status = napi_typeof(env, args[2], &valuetype);
      if(status != napi_ok){
        delete work;
        napi_throw_error(env, nullptr, "Invalid timeout_sec input");
        return nullptr;
      }
      if(valuetype == napi_number){
        status = napi_get_value_uint32(env, args[2], &work->timeout_sec);
        if (status != napi_ok) {
          delete work;
          napi_throw_error(env, nullptr, "Invalid timeout_sec input");
          return nullptr;
        }
      }
    }
    work->success = false;

    napi_create_promise(env, &work->deferred, &promise);

    napi_value resource_name;
    napi_create_string_utf8(env, "ExecAsync", NAPI_AUTO_LENGTH, &resource_name);

    napi_create_async_work(env, nullptr, resource_name, ExecuteAsync, CompleteAsync, work, &work->async_work);
    napi_queue_async_work(env, work->async_work);

    return promise;
}

// napi_value SetDebugMode(napi_env env, napi_callback_info info) {
//     size_t argc = 1;
//     napi_value args[1];
//     bool enable;

//     napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

//     if (argc < 1) {
//         napi_throw_type_error(env, nullptr, "Wrong number of arguments");
//         return nullptr;
//     }

//     napi_get_value_bool(env, args[0], &enable);
//     debug_enabled = enable;
//     DEBUG_LOG("Debug mode %s", enable ? "enabled" : "disabled");

//     napi_value result;
//     napi_get_boolean(env, debug_enabled, &result);
//     return result;
// }

// napi_value GetCacheStats(napi_env env, napi_callback_info info) {
//     napi_value result;
//     napi_create_object(env, &result);
//     struct rusage usage;
//     getrusage(RUSAGE_SELF, &usage);
//     napi_value maxrss;
//     napi_create_int64(env, usage.ru_maxrss, &maxrss);
//     napi_set_named_property(env, result, "max_rss", maxrss);
//     return result;
// }

napi_value SetCacheSize(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    int64_t new_size;

    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    napi_status status;
    if (argc < 1) {
        napi_throw_type_error(env, nullptr, "Wrong number of arguments");
        return nullptr;
    }

    status=napi_get_value_int64(env, args[0], &new_size);
    if(!CheckNapiStatus(env,status,"error loading int64")){
        return nullptr;
    }
    if (new_size <= 0) {
        napi_throw_error(env, nullptr, "Cache size must be positive");
        return nullptr;
    }

    DEBUG_LOG("Changing cache size from %zu to %lld", global_cache_size, new_size);
    size_t old_size = global_cache_size;

    global_cache_size = validate_cache_size(static_cast<size_t>(new_size));
    cache.resize(global_cache_size);

    napi_value result;
    napi_create_int64(env, global_cache_size, &result);
    return result;
}

napi_value Init(napi_env env, napi_value exports) {
    napi_value exec_sync, exec_async, cache_size_fn,cache_stats_fn;

    // jq never calls onig_initialize, so oniguruma initializes itself on the first regex
    // compile without a lock. Threads compiling their first regex at the same time corrupt
    // the heap. Initialize it here, before any jq call can run. Init runs per Worker too;
    // the function-local static runs the init once even when two Workers load at once.
    // No onig_end: Node never unloads addons, so it would only run at exit, possibly while
    // threadpool threads still compile regexes.
    static const int onig_status = [] {
        OnigEncoding encodings[] = {ONIG_ENCODING_UTF8};
        return onig_initialize(encodings, 1);
    }();
    if (onig_status != ONIG_NORMAL) {
        napi_throw_error(env, nullptr, "Failed to initialize oniguruma");
        return nullptr;
    }

    // At most one call per threadpool thread plus the main thread runs a filter at once.
    cache.set_per_filter_idle_cap(get_uv_thread_pool_size() + 1);

    napi_create_function(env, "execSync", NAPI_AUTO_LENGTH, ExecSync, nullptr, &exec_sync);
    napi_create_function(env, "execAsync", NAPI_AUTO_LENGTH, ExecAsync, nullptr, &exec_async);
    // napi_create_function(env, "setDebugMode", NAPI_AUTO_LENGTH, SetDebugMode, nullptr, &debug_fn);
    napi_create_function(env, "setCacheSize", NAPI_AUTO_LENGTH, SetCacheSize, nullptr, &cache_size_fn);
    // napi_create_function(env, "getCacheStats", NAPI_AUTO_LENGTH, GetCacheStats, nullptr, &cache_stats_fn);
    napi_set_named_property(env, exports, "execSync", exec_sync);
    napi_set_named_property(env, exports, "execAsync", exec_async);
    // napi_set_named_property(env, exports, "setDebugMode", debug_fn);
    napi_set_named_property(env, exports, "setCacheSize", cache_size_fn);
    // napi_set_named_property(env, exports, "getCacheStats", cache_stats_fn);
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)

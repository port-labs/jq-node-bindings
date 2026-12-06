#include <list>
#include <unordered_map>
#include <assert.h>
#include <string>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <memory>
#include <mutex>
#include <vector>
#include <deque>
#include <thread>
#include <condition_variable>

#include "src/binding.h"
#include "oniguruma.h"


static size_t global_cache_size = 100;
static unsigned int global_timeout_sec = 5;

/* execAsync runs on the addon's own threads, not libuv's threadpool, so jq can't hold up fs, dns
 * and zlib work queued there. JQ_NODE_BINDINGS_THREADS sets how many; 4 matches libuv's default. */
static size_t jq_thread_count() {
    static const size_t count = [] {
        const char* value = getenv("JQ_NODE_BINDINGS_THREADS");
        int n = value != nullptr ? atoi(value) : 0;
        return n > 0 ? static_cast<size_t>(n) : static_cast<size_t>(4);
    }();
    return count;
}

static size_t validate_cache_size(size_t requested_size) {
    size_t min_size = jq_thread_count();
    size_t new_size = std::max(requested_size, min_size);
    if(requested_size < min_size){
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
        // A filter that failed to compile keeps its error, so a bad filter in a mapping isn't
        // compiled again for every entity. It counts as one program against the budget.
        bool failed = false;
        std::string error;
    };

    struct Stats {
        size_t hits = 0;             // calls served by an idle program
        size_t compiles = 0;         // programs compiled
        size_t compile_errors = 0;   // compiles that failed
        size_t error_hits = 0;       // calls answered from a cached compile error
        size_t evictions = 0;        // idle programs and cached errors freed for the budget
        size_t programs = 0;
        size_t idle_programs = 0;
        size_t filters = 0;
        size_t budget = 0;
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
            if (entry->failed) {
                stats.error_hits++;
                err = entry->error;
                return nullptr;
            }
            if (!entry->idle.empty()) {
                stats.hits++;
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
        bool compile_failed = false;
        jq_state* jq = jq_init();
        if (jq == nullptr) {
            err = "Failed to initialize jq";
        } else {
            jq_set_error_cb(jq, throw_err_cb, &err_msg);
            if (!jq_compile(jq, filter.c_str())) {
                jq_teardown(&jq);
                compile_failed = true;
                err = err_msg.buf[0] ? err_msg.buf : "jq: compile error";
            } else {
                jq_set_error_cb(jq, discard_err_cb, nullptr);
            }
        }
        std::lock_guard<std::mutex> guard(mutex);
        stats.compiles++;
        if (jq != nullptr) return jq;
        entry->total--;
        if (compile_failed) {
            stats.compile_errors++;
            if (!entry->failed && entry->total == 0) {
                // Keep the entry as the cached error; it already counts as one program.
                entry->failed = true;
                entry->error = err;
                cached_errors++;
                return nullptr;
            }
        }
        programs--;
        drop_if_empty(entry);
        return nullptr;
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

    Stats get_stats() {
        std::lock_guard<std::mutex> guard(mutex);
        Stats s = stats;
        s.programs = programs;
        s.idle_programs = idle_programs;
        s.filters = entries.size();
        s.budget = budget;
        return s;
    }

private:
    std::mutex mutex;
    std::unordered_map<std::string, Entry*> entries;
    std::list<Entry*> lru;  // most recently used first
    size_t programs = 0;    // all live programs, idle and in use
    size_t idle_programs = 0;
    size_t cached_errors = 0;  // failed entries; each counts in programs
    size_t budget = 100;
    Stats stats;
    size_t per_filter_idle_cap = 5;

    void drop_if_empty(Entry* entry) {
        if (entry->total != 0 || entry->failed) return;
        lru.erase(entry->lru_pos);
        entries.erase(entry->filter);
        delete entry;
    }

    /* Frees idle programs from the least recently used filters until the budget holds. Programs in use
     * are never freed here; they come back through release. Caller holds the lock. */
    void evict_idle(std::vector<jq_state*>& to_free) {
        auto it = lru.end();
        while (programs > budget && idle_programs + cached_errors > 0 && it != lru.begin()) {
            --it;
            Entry* entry = *it;
            while (programs > budget && !entry->idle.empty()) {
                to_free.push_back(entry->idle.back());
                entry->idle.pop_back();
                idle_programs--;
                entry->total--;
                programs--;
                stats.evictions++;
            }
            if (entry->failed) {
                // A cached error holds no program: drop it whole.
                cached_errors--;
                programs--;
                stats.evictions++;
                entry->failed = false;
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

// Never freed: jq threads may still use it while exit() runs static destructors.
static ProgramCache& cache = *new ProgramCache();

std::string FromNapiString(napi_env env, napi_value value) {
    size_t str_size;
    napi_status status=napi_get_value_string_utf8(env, value, nullptr, 0, &str_size);
    if(!CheckNapiStatus(env,status,"error loading string lenth")){
        return "";
    }
    // Write straight into the string's buffer; napi also writes the terminating NUL at [size].
    std::string result(str_size, '\0');
    status=napi_get_value_string_utf8(env, value, &result[0], str_size + 1, &str_size);
    if(!CheckNapiStatus(env,status,"error loading string")){
        return "";
    }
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

    jv input = jv_parse_sized(json.c_str(), json.size());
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

/* Per Node environment (the main thread and each Worker): the thread-safe function that brings
 * results back to its JS thread, and how many calls are in flight. Only that JS thread touches
 * pending. Node frees the thread-safe function when the environment shuts down, even while jq
 * threads still hold it, so jq threads call it only under mutex and while closed is false. */
struct EnvData {
    napi_threadsafe_function tsfn;
    size_t pending = 0;
    std::mutex mutex;
    bool closed = false;
};

struct AsyncWork {
    /* input */
    std::string json;
    std::string filter;
    unsigned int timeout_sec;
    /* promise */
    napi_deferred deferred;
    std::shared_ptr<EnvData> env_data;  // outlives the environment if a jq thread still holds the work
    /* output */
    bool is_undefined;
    std::string result;
    std::string error;
    bool success;
};

/* Runs on a jq thread. */
static void RunJq(AsyncWork* work) {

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
}

void reject_with_error_message(napi_env env, napi_deferred deferred, std::string error_message){
    napi_value error;
    napi_create_string_utf8(env, error_message.c_str(), NAPI_AUTO_LENGTH, &error);
    napi_value error_obj;
    napi_create_object(env, &error_obj);
    napi_set_named_property(env, error_obj, "message", error);
    napi_reject_deferred(env, deferred, error_obj);
}

/* Runs on the JS thread that called execAsync. */
static void CompleteOnJsThread(napi_env env, napi_value, void*, void* data) {
    AsyncWork* work = static_cast<AsyncWork*>(data);
    if (env == nullptr) {  // the environment is shutting down
        delete work;
        return;
    }
    EnvData* env_data = work->env_data.get();
    if (--env_data->pending == 0) {
        // Nothing in flight: don't keep the process alive.
        napi_unref_threadsafe_function(env, env_data->tsfn);
    }

    if (!work->success) {
        reject_with_error_message(env, work->deferred, work->error.empty() ? "Got error from async work" : work->error);
        delete work;
        return;
    }
    // Resolve with the JSON text and let JS parse it: JSON.parse builds the value much faster than
    // parsing it again into jq values and converting those one property at a time.
    napi_value ret;
    if (work->is_undefined) {
        napi_get_undefined(env, &ret);
    } else if (napi_create_string_utf8(env, work->result.data(), work->result.size(), &ret) != napi_ok) {
        reject_with_error_message(env, work->deferred, "error creating napi string");
        delete work;
        return;
    }
    napi_resolve_deferred(env, work->deferred, ret);
    delete work;
}

/* The addon's jq threads and their queue. Allocated once and never freed: the threads run until the
 * process exits, and destroying the mutex or queue at exit under them would crash. */
class JqThreads {
public:
    explicit JqThreads(size_t count) {
        for (size_t i = 0; i < count; i++) std::thread(&JqThreads::run, this).detach();
    }

    void push(AsyncWork* work) {
        {
            std::lock_guard<std::mutex> guard(mutex);
            queue.push_back(work);
        }
        ready.notify_one();
    }

private:
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<AsyncWork*> queue;

    void run() {
        for (;;) {
            AsyncWork* work;
            {
                std::unique_lock<std::mutex> lock(mutex);
                ready.wait(lock, [this] { return !queue.empty(); });
                work = queue.front();
                queue.pop_front();
            }
            RunJq(work);
            std::shared_ptr<EnvData> env_data = work->env_data;
            {
                std::lock_guard<std::mutex> guard(env_data->mutex);
                if (!env_data->closed &&
                    napi_call_threadsafe_function(env_data->tsfn, work, napi_tsfn_nonblocking) == napi_ok) {
                    work = nullptr;  // the JS thread owns it now
                }
            }
            delete work;  // the environment is shutting down; nobody waits for the promise
        }
    }
};

static JqThreads* jq_threads() {
    static JqThreads* threads = new JqThreads(jq_thread_count());
    return threads;
}

napi_value ExecAsync(napi_env env, napi_callback_info info) {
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

    std::shared_ptr<EnvData>* env_data;
    if (napi_get_instance_data(env, reinterpret_cast<void**>(&env_data)) != napi_ok || env_data == nullptr) {
        delete work;
        napi_throw_error(env, nullptr, "jq-node-bindings is not initialized");
        return nullptr;
    }
    work->env_data = *env_data;
    napi_create_promise(env, &work->deferred, &promise);
    if ((*env_data)->pending++ == 0) {
        // Calls are in flight: keep the process alive until they complete.
        napi_ref_threadsafe_function(env, (*env_data)->tsfn);
    }
    jq_threads()->push(work);
    return promise;
}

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

    global_cache_size = validate_cache_size(static_cast<size_t>(new_size));
    cache.resize(global_cache_size);

    napi_value result;
    napi_create_int64(env, global_cache_size, &result);
    return result;
}

napi_value GetStats(napi_env env, napi_callback_info info) {
    ProgramCache::Stats s = cache.get_stats();
    napi_value result;
    napi_create_object(env, &result);
    const std::pair<const char*, size_t> fields[] = {
        {"hits", s.hits}, {"compiles", s.compiles}, {"compileErrors", s.compile_errors},
        {"errorHits", s.error_hits}, {"evictions", s.evictions}, {"programs", s.programs},
        {"idlePrograms", s.idle_programs}, {"filters", s.filters}, {"budget", s.budget},
    };
    for (const auto& f : fields) {
        napi_value v;
        napi_create_double(env, static_cast<double>(f.second), &v);
        napi_set_named_property(env, result, f.first, v);
    }
    return result;
}

napi_value Init(napi_env env, napi_value exports) {
    napi_value exec_sync, exec_async, cache_size_fn, stats_fn;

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

    auto env_data = std::make_shared<EnvData>();
    napi_value tsfn_name;
    napi_create_string_utf8(env, "jq-node-bindings", NAPI_AUTO_LENGTH, &tsfn_name);
    if (napi_create_threadsafe_function(env, nullptr, nullptr, tsfn_name, 0, 1, nullptr, nullptr,
                                        nullptr, CompleteOnJsThread, &env_data->tsfn) != napi_ok) {
        napi_throw_error(env, nullptr, "Failed to create the jq completion queue");
        return nullptr;
    }
    napi_unref_threadsafe_function(env, env_data->tsfn);
    // Cleanup hooks run in reverse order of registration, so this one runs before Node frees the
    // thread-safe function registered above.
    napi_add_env_cleanup_hook(env, [](void* arg) {
        auto* data = static_cast<std::shared_ptr<EnvData>*>(arg);
        {
            std::lock_guard<std::mutex> guard((*data)->mutex);
            (*data)->closed = true;
        }
        delete data;
    }, new std::shared_ptr<EnvData>(env_data));
    napi_set_instance_data(env, new std::shared_ptr<EnvData>(env_data),
        [](napi_env, void* data, void*) { delete static_cast<std::shared_ptr<EnvData>*>(data); }, nullptr);

    // At most one call per jq thread plus the main thread runs a filter at once.
    cache.set_per_filter_idle_cap(jq_thread_count() + 1);

    napi_create_function(env, "execSync", NAPI_AUTO_LENGTH, ExecSync, nullptr, &exec_sync);
    napi_create_function(env, "execAsync", NAPI_AUTO_LENGTH, ExecAsync, nullptr, &exec_async);
    napi_create_function(env, "setCacheSize", NAPI_AUTO_LENGTH, SetCacheSize, nullptr, &cache_size_fn);
    napi_create_function(env, "getStats", NAPI_AUTO_LENGTH, GetStats, nullptr, &stats_fn);
    napi_set_named_property(env, exports, "execSync", exec_sync);
    napi_set_named_property(env, exports, "execAsync", exec_async);
    napi_set_named_property(env, exports, "setCacheSize", cache_size_fn);
    napi_set_named_property(env, exports, "getStats", stats_fn);
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)
